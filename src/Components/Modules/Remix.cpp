#include "Remix.hpp"
#include "Command.hpp"
#include "D3D9Ex.hpp"
#include "Flags.hpp"
#include "Renderer.hpp"

// Tracy comes with the hash that Remix identifies textures by.
//
#define XXH_INLINE_ALL
#include <../server/tracy_xxhash.h>

namespace Components
{
  Remix::Device* Remix::RemixDevice;
  Remix::RB_DrawScene_t* Remix::RB_DrawScene;

  Dvar::Var Remix::RRemixLights;
  Dvar::Var Remix::RRemixLightScale;

  namespace
  {
    constexpr UINT kSamplers = 16;
    constexpr UINT kSamplerStates = D3DSAMP_DMAPOFFSET + 1;
    constexpr UINT kStreams = 4;
    constexpr UINT kTargets = 4;
    constexpr UINT kConstants = 256;
    constexpr UINT kRenderStates = 256;

    // Remix takes over at most this many lights with one draw call.
    //
    constexpr UINT kLightSlots = 8;

    constexpr UINT kRingSize = 16 * 1024 * 1024;
    constexpr UINT kIndexRingSize = 1024 * 1024;

    struct Vertex
    {
      float position[3];
      float normal[3];
      D3DCOLOR color;
      float texCoord[2];
    };

    static_assert(sizeof(Vertex) == 36);

    constexpr DWORD kVertexFormat = D3DFVF_XYZ | D3DFVF_NORMAL | D3DFVF_DIFFUSE | D3DFVF_TEX1;

    // The part of Remix's C API (remix_c.h) that we use, which comes down to
    // changing its settings while it runs.
    //
    using SetConfigVariable_t = int(WINAPI*)(const char* key, const char* value);

    struct InitializeInfo
    {
      int type;
      void* next;
      std::uint64_t version;
    };

    struct RemixInterface
    {
      void* before[10];
      SetConfigVariable_t setConfigVariable;
      void* after[11];
    };

    constexpr int kInitializeInfoType = 1;
    constexpr std::uint64_t kApiVersion = 6 << 16;

    SetConfigVariable_t SetConfigVariable;

    struct VertexShaderInfo
    {
      int world = -1;
      int viewProjection = -1;
      int worldViewProjection = -1;
      int falloffParms = -1;
      int falloffBeginColor = -1;
      int falloffEndColor = -1;
    };

    struct PixelShaderInfo
    {
      int colorMap = -1;
    };

    // Where stream 0 keeps the attributes we convert. An offset of -1 means
    // that the vertex doesn't have it.
    //
    struct VertexLayout
    {
      int position = -1;
      int normal = -1;
      int color = -1;
      int texCoord = -1;
      BYTE normalType = 0;
      BYTE colorType = 0;
      BYTE texCoordType = 0;

      auto operator<=>(const VertexLayout&) const = default;
    };

    struct Stream
    {
      IDirect3DVertexBuffer9* buffer;
      UINT offset;
      UINT stride;
    };

    struct BufferKey
    {
      IDirect3DVertexBuffer9* buffer;
      UINT offset;
      UINT stride;
      VertexLayout layout;

      auto operator<=>(const BufferKey&) const = default;
    };

    struct Stats
    {
      int converted;
      int dynamic;
      int quads;
      int noMatrix;
      int noVertices;
      int noColorWrite;
      int otherTarget;
      int orthographic;
      int untextured;
      int lights;
      int sky;
    };

    // The number of rows in a texture's memory, which are of blocks if it's
    // compressed.
    //
    UINT GetRows(const D3DSURFACE_DESC& desc)
    {
      const bool compressed = desc.Format == D3DFMT_DXT1 || desc.Format == D3DFMT_DXT3 || desc.Format == D3DFMT_DXT5;
      return compressed ? (desc.Height + 3) / 4 : desc.Height;
    }

    // Call f with the name, the register set, the first register and the
    // register count of every constant in the shader's constant table.
    //
    template <typename F>
    void ForEachConstant(const DWORD* code, F f)
    {
      const DWORD* token = code + 1;
      while (*token != D3DSIO_END)
      {
        if ((*token & D3DSI_OPCODE_MASK) != D3DSIO_COMMENT) return;

        const auto length = (*token & D3DSI_COMMENTSIZE_MASK) >> D3DSI_COMMENTSIZE_SHIFT;
        if (length > 7 && token[1] == MAKEFOURCC('C', 'T', 'A', 'B'))
        {
          struct ConstantInfo
          {
            DWORD name;
            WORD registerSet;
            WORD registerIndex;
            WORD registerCount;
            WORD reserved;
            DWORD typeInfo;
            DWORD defaultValue;
          };

          const auto* table = reinterpret_cast<const char*>(token + 2);
          const auto count = token[2 + 3];
          const auto* info = reinterpret_cast<const ConstantInfo*>(table + token[2 + 4]);

          for (DWORD i = 0; i < count; ++i)
            f(std::string_view(table + info[i].name), info[i].registerSet, info[i].registerIndex, info[i].registerCount);

          return;
        }

        token += length + 1;
      }
    }

    // The matrices in shader registers are transposed: a register holds a
    // column of the matrix.
    //
    D3DMATRIX MatrixFromRegisters(const float (*registers)[4])
    {
      D3DMATRIX result;
      for (int row = 0; row < 4; ++row)
        for (int column = 0; column < 4; ++column)
          result.m[row][column] = registers[column][row];

      return result;
    }

    D3DMATRIX Identity()
    {
      D3DMATRIX result{};
      for (int i = 0; i < 4; ++i) result.m[i][i] = 1.0f;
      return result;
    }

    // Same as the game's shaders: the first three bytes are a direction in
    // [-1, 1] and the last one its scale.
    //
    void UnpackNormal(const BYTE* packed, float* normal)
    {
      const float scale = (static_cast<float>(packed[3]) + 192.0f) / 32385.0f;
      for (int i = 0; i < 3; ++i)
        normal[i] = (static_cast<float>(packed[i]) - 127.0f) * scale;
    }

    // Remix only makes billboards, which face every ray and fade where they cut
    // into something, out of quads with the indices A B C, A C D. The game's
    // effects go A B C, C D A. So turn both triangles until they match, which
    // keeps the side that they face.
    //
    bool ReorderQuad(const std::uint16_t* in, std::uint16_t* out)
    {
      const auto findOther = [](const std::uint16_t* from, const std::uint16_t* triangle)
      {
        int other = -1;
        for (int i = 0; i < 3; ++i)
        {
          if (from[i] == triangle[0] || from[i] == triangle[1] || from[i] == triangle[2]) continue;
          if (other >= 0) return -1;
          other = i;
        }
        return other;
      };

      const int b = findOther(in, in + 3);
      const int d = findOther(in + 3, in);
      if (b < 0 || d < 0) return false;

      for (int i = 0; i < 3; ++i)
      {
        out[i] = in[(b + 2 + i) % 3];
        out[3 + i] = in[3 + (d + 1 + i) % 3];
      }

      return out[0] == out[3] && out[2] == out[4];
    }

    float HalfToFloat(std::uint16_t half)
    {
      const std::uint32_t sign = (half & 0x8000u) << 16;
      const std::uint32_t rest = half & 0x7FFFu;

      // Too small for a texture coordinate to matter, so don't bother with
      // denormals.
      //
      if (rest < 0x400) return std::bit_cast<float>(sign);
      return std::bit_cast<float>(sign | ((rest << 13) + 0x38000000u));
    }

    void ConvertVertex(const BYTE* in, const VertexLayout& layout, Vertex& out)
    {
      std::memcpy(out.position, in + layout.position, sizeof(out.position));

      out.normal[0] = out.normal[1] = 0.0f;
      out.normal[2] = 1.0f;
      if (layout.normal >= 0)
      {
        if (layout.normalType == D3DDECLTYPE_FLOAT3) std::memcpy(out.normal, in + layout.normal, sizeof(out.normal));
        else UnpackNormal(in + layout.normal, out.normal);
      }

      out.color = 0xFFFFFFFF;
      if (layout.color >= 0)
      {
        const BYTE* color = in + layout.color;
        if (layout.colorType == D3DDECLTYPE_D3DCOLOR) std::memcpy(&out.color, color, sizeof(out.color));
        else out.color = D3DCOLOR_RGBA(color[0], color[1], color[2], color[3]);
      }

      out.texCoord[0] = out.texCoord[1] = 0.0f;
      if (layout.texCoord >= 0)
      {
        if (layout.texCoordType == D3DDECLTYPE_FLOAT16_2 || layout.texCoordType == D3DDECLTYPE_UBYTE4)
        {
          // The game packs v first.
          //
          const auto* half = reinterpret_cast<const std::uint16_t*>(in + layout.texCoord);
          out.texCoord[0] = HalfToFloat(half[1]);
          out.texCoord[1] = HalfToFloat(half[0]);
        }
        else
        {
          std::memcpy(out.texCoord, in + layout.texCoord, sizeof(out.texCoord));
        }
      }
    }

    // The game's main thread waits for the GPU by polling a query while the
    // render thread draws. Remix may flush the device to answer, without
    // locking it, and crashes if the render thread is just doing the same. So
    // only let the thread that issued a query flush for it. It's going to
    // present soon, so the query finishes either way.
    //
    class Query : public IDirect3DQuery9
    {
    public:
      Query(IDirect3DQuery9* original) : original_(original) {}
      virtual ~Query() {}

      HRESULT WINAPI QueryInterface(REFIID riid, void** ppvObj) override { return this->original_->QueryInterface(riid, ppvObj); }
      ULONG WINAPI AddRef() override { return this->original_->AddRef(); }

      ULONG WINAPI Release() override
      {
        const ULONG references = this->original_->Release();
        if (!references) delete this;
        return references;
      }

      HRESULT WINAPI GetDevice(IDirect3DDevice9** ppDevice) override { return this->original_->GetDevice(ppDevice); }
      D3DQUERYTYPE WINAPI GetType() override { return this->original_->GetType(); }
      DWORD WINAPI GetDataSize() override { return this->original_->GetDataSize(); }

      HRESULT WINAPI Issue(DWORD dwIssueFlags) override
      {
        this->thread_ = GetCurrentThreadId();
        return this->original_->Issue(dwIssueFlags);
      }

      HRESULT WINAPI GetData(void* pData, DWORD dwSize, DWORD dwGetDataFlags) override
      {
        if (GetCurrentThreadId() != this->thread_) dwGetDataFlags &= ~static_cast<DWORD>(D3DGETDATA_FLUSH);
        return this->original_->GetData(pData, dwSize, dwGetDataFlags);
      }

    private:
      IDirect3DQuery9* original_;
      std::atomic<DWORD> thread_ = 0;
    };
  }

  class Remix::Device : public D3D9Ex::D3D9Device
  {
  public:
    Device(IDirect3DDevice9* original) : D3D9Device(original)
    {
      this->GetBackBufferPointer();
    }

    ~Device() override
    {
      if (RemixDevice == this) RemixDevice = nullptr;
    }

    // Start redrawing. From here on the state that the game sets is only
    // written down, since every draw call brings its own.
    //
    void BeginScene3D(const Game::GfxViewInfo* viewInfo)
    {
      std::memcpy(this->view_.m, &viewInfo->viewParms.viewMatrix, sizeof(this->view_.m));
      std::memcpy(this->projection_.m, &viewInfo->viewParms.projectionMatrix, sizeof(this->projection_.m));
      std::memcpy(this->origin_, viewInfo->viewParms.camera.origin, sizeof(this->origin_));

      // The view only rotates, for the same reason that the shaders work
      // relative to the camera (see GetTransforms()). Remix needs to know
      // where the camera is.
      //
      for (int i = 0; i < 3; ++i)
        this->view_.m[3][i] = -(this->origin_[0] * this->view_.m[0][i] + this->origin_[1] * this->view_.m[1][i] + this->origin_[2] * this->view_.m[2][i]);

      this->inScene_ = true;
      this->sceneDrawn_ = true;
      this->skyDrawn_ = false;
      this->currentTexture_ = nullptr;
      this->currentSampler_ = -1;

      auto* device = this->m_pIDirect3DDevice9;
      device->SetRenderTarget(0, this->backBuffer_);
      for (UINT i = 1; i < kTargets; ++i)
        if (this->targets_[i]) device->SetRenderTarget(i, nullptr);
      device->SetDepthStencilSurface(nullptr);
      device->SetViewport(&this->viewport_);

      device->SetVertexShader(nullptr);
      device->SetPixelShader(nullptr);
      device->SetFVF(kVertexFormat);
      device->SetRenderState(D3DRS_LIGHTING, FALSE);

      for (UINT i = 0; i < kSamplers; ++i) device->SetTexture(i, nullptr);

      device->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_MODULATE);
      device->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
      device->SetTextureStageState(0, D3DTSS_COLORARG2, D3DTA_DIFFUSE);
      device->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_MODULATE);
      device->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
      device->SetTextureStageState(0, D3DTSS_ALPHAARG2, D3DTA_DIFFUSE);
      device->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
      device->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);

      device->SetTransform(D3DTS_VIEW, &this->view_);

      this->CollectLights();
    }

    void EndScene3D()
    {
      this->inScene_ = false;

      this->RestoreState();
    }

    void EndFrame()
    {
      this->sceneDrawn_ = false;
      this->lastStats_ = this->stats_;
      this->stats_ = {};

      // The converted buffers hold a reference to the game's, so once ours
      // is the only one left the game has unloaded it.
      //
      if (++this->frame_ % 256 == 0)
      {
        std::erase_if(this->buffers_, [](const auto& entry)
        {
          auto* source = entry.first.buffer;
          source->AddRef();
          if (source->Release() > entry.second.references) return false;

          if (entry.second.converted) entry.second.converted->Release();
          source->Release();
          return true;
        });
      }
    }

    void PrintStats() const
    {
      const auto& s = this->lastStats_;
      Logger::Print("remix: {} draws converted ({} from dynamic buffers, {} of quads), {} lights, sky {}, {} buffers cached\n",
        s.converted, s.dynamic, s.quads, s.lights, s.sky, this->buffers_.size());
      Logger::Print("remix: skipped {} without matrices, {} without vertices, {} without color, {} to other targets, {} flat; {} without a color map\n",
        s.noMatrix, s.noVertices, s.noColorWrite, s.otherTarget, s.orthographic, s.untextured);
    }

    HRESULT WINAPI Reset(D3DPRESENT_PARAMETERS* pPresentationParameters) override
    {
      this->ReleaseResources();

      const HRESULT result = this->m_pIDirect3DDevice9->Reset(pPresentationParameters);
      if (SUCCEEDED(result))
      {
        // A reset puts the device back to its defaults.
        //
        std::memset(this->streams_, 0, sizeof(this->streams_));
        std::memset(this->textures_, 0, sizeof(this->textures_));
        std::memset(this->targets_, 0, sizeof(this->targets_));
        std::memset(this->samplerStateSet_, 0, sizeof(this->samplerStateSet_));
        this->indices_ = nullptr;
        this->depthStencil_ = nullptr;
        this->vertexShader_ = nullptr;
        this->pixelShader_ = nullptr;
        this->declaration_ = nullptr;
        this->GetBackBufferPointer();
      }

      return result;
    }

    // The base class moves managed resources to the default pool for the
    // extended interface. We have a plain one, and we want to read the
    // vertices back.
    //
    HRESULT WINAPI CreateTexture(UINT Width, UINT Height, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9** ppTexture, HANDLE* pSharedHandle) override
    {
      const HRESULT result = this->m_pIDirect3DDevice9->CreateTexture(Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
      if (SUCCEEDED(result))
      {
        // It can take the place of one that is gone.
        //
        std::lock_guard _(this->mutex_);
        this->particles_.erase(*ppTexture);
      }

      return result;
    }

    HRESULT WINAPI CreateVolumeTexture(UINT Width, UINT Height, UINT Depth, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DVolumeTexture9** ppVolumeTexture, HANDLE* pSharedHandle) override
    {
      return this->m_pIDirect3DDevice9->CreateVolumeTexture(Width, Height, Depth, Levels, Usage, Format, Pool, ppVolumeTexture, pSharedHandle);
    }

    HRESULT WINAPI CreateCubeTexture(UINT EdgeLength, UINT Levels, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DCubeTexture9** ppCubeTexture, HANDLE* pSharedHandle) override
    {
      return this->m_pIDirect3DDevice9->CreateCubeTexture(EdgeLength, Levels, Usage, Format, Pool, ppCubeTexture, pSharedHandle);
    }

    HRESULT WINAPI CreateIndexBuffer(UINT Length, DWORD Usage, D3DFORMAT Format, D3DPOOL Pool, IDirect3DIndexBuffer9** ppIndexBuffer, HANDLE* pSharedHandle) override
    {
      // Same as the vertices below.
      //
      const bool dynamic = (Usage & D3DUSAGE_DYNAMIC) != 0;
      if (dynamic)
      {
        Usage &= ~static_cast<DWORD>(D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY);
        Pool = D3DPOOL_SYSTEMMEM;
      }

      const HRESULT result = this->m_pIDirect3DDevice9->CreateIndexBuffer(Length, Usage, Format, Pool, ppIndexBuffer, pSharedHandle);
      if (SUCCEEDED(result))
      {
        std::lock_guard _(this->mutex_);
        if (dynamic && Format == D3DFMT_INDEX16) this->dynamicIndexBuffers_.insert(*ppIndexBuffer);
        else this->dynamicIndexBuffers_.erase(*ppIndexBuffer);
      }

      return result;
    }

    HRESULT WINAPI CreateVertexBuffer(UINT Length, DWORD Usage, DWORD FVF, D3DPOOL Pool, IDirect3DVertexBuffer9** ppVertexBuffer, HANDLE* pSharedHandle) override
    {
      const bool dynamic = (Usage & D3DUSAGE_DYNAMIC) != 0;

      // Keep the dynamic buffers in system memory. We read them every frame
      // and that is very slow from the memory drivers use for them.
      //
      Usage &= ~static_cast<DWORD>(D3DUSAGE_WRITEONLY);
      if (dynamic)
      {
        Usage &= ~static_cast<DWORD>(D3DUSAGE_DYNAMIC);
        Pool = D3DPOOL_SYSTEMMEM;
      }

      const HRESULT result = this->m_pIDirect3DDevice9->CreateVertexBuffer(Length, Usage, FVF, Pool, ppVertexBuffer, pSharedHandle);
      if (SUCCEEDED(result))
      {
        std::lock_guard _(this->mutex_);
        if (dynamic) this->dynamicBuffers_.insert(*ppVertexBuffer);
        else this->dynamicBuffers_.erase(*ppVertexBuffer);
      }

      return result;
    }

    HRESULT WINAPI CreateQuery(D3DQUERYTYPE Type, IDirect3DQuery9** ppQuery) override
    {
      const HRESULT result = this->m_pIDirect3DDevice9->CreateQuery(Type, ppQuery);
      if (SUCCEEDED(result) && ppQuery) *ppQuery = new Query(*ppQuery);

      return result;
    }

    HRESULT WINAPI CreateVertexShader(CONST DWORD* pFunction, IDirect3DVertexShader9** ppShader) override
    {
      const HRESULT result = this->m_pIDirect3DDevice9->CreateVertexShader(pFunction, ppShader);
      if (SUCCEEDED(result))
      {
        VertexShaderInfo info;
        ForEachConstant(pFunction, [&info](std::string_view name, WORD, WORD index, WORD)
        {
          if (name == "worldMatrix"sv) info.world = index;
          else if (name == "viewProjectionMatrix"sv) info.viewProjection = index;
          else if (name == "worldViewProjectionMatrix"sv) info.worldViewProjection = index;
          else if (name == "falloffParms"sv) info.falloffParms = index;
          else if (name == "falloffBeginColor"sv) info.falloffBeginColor = index;
          else if (name == "falloffEndColor"sv) info.falloffEndColor = index;
        });

        std::lock_guard _(this->mutex_);
        this->vertexShaders_[*ppShader] = info;
      }

      return result;
    }

    HRESULT WINAPI CreatePixelShader(CONST DWORD* pFunction, IDirect3DPixelShader9** ppShader) override
    {
      const HRESULT result = this->m_pIDirect3DDevice9->CreatePixelShader(pFunction, ppShader);
      if (SUCCEEDED(result))
      {
        // Materials that blend several layers number their maps, and the
        // first one is the base. The table is sorted by name. The sky has a
        // name of its own.
        //
        PixelShaderInfo info;
        ForEachConstant(pFunction, [&info](std::string_view name, WORD set, WORD index, WORD)
        {
          if (set == 3 && info.colorMap < 0 && index < kSamplers && (name.starts_with("colorMap"sv) || name.starts_with("skyMap"sv))) info.colorMap = index;
        });

        std::lock_guard _(this->mutex_);
        this->pixelShaders_[*ppShader] = info;
      }

      return result;
    }

    HRESULT WINAPI SetVertexShader(IDirect3DVertexShader9* pShader) override
    {
      this->vertexShader_ = pShader;
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->SetVertexShader(pShader);
    }

    HRESULT WINAPI SetPixelShader(IDirect3DPixelShader9* pShader) override
    {
      this->pixelShader_ = pShader;
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->SetPixelShader(pShader);
    }

    HRESULT WINAPI SetVertexShaderConstantF(UINT StartRegister, CONST float* pConstantData, UINT Vector4fCount) override
    {
      if (StartRegister < kConstants)
        std::memcpy(this->constants_[StartRegister], pConstantData, std::min(Vector4fCount, kConstants - StartRegister) * sizeof(float[4]));

      return this->m_pIDirect3DDevice9->SetVertexShaderConstantF(StartRegister, pConstantData, Vector4fCount);
    }

    HRESULT WINAPI SetVertexDeclaration(IDirect3DVertexDeclaration9* pDecl) override
    {
      this->declaration_ = pDecl;
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->SetVertexDeclaration(pDecl);
    }

    HRESULT WINAPI SetStreamSource(UINT StreamNumber, IDirect3DVertexBuffer9* pStreamData, UINT OffsetInBytes, UINT Stride) override
    {
      if (StreamNumber < kStreams)
      {
        this->streams_[StreamNumber] = { pStreamData, OffsetInBytes, Stride };
        if (this->inScene_) return D3D_OK;
      }

      return this->m_pIDirect3DDevice9->SetStreamSource(StreamNumber, pStreamData, OffsetInBytes, Stride);
    }

    HRESULT WINAPI SetIndices(IDirect3DIndexBuffer9* pIndexData) override
    {
      this->indices_ = pIndexData;
      return this->m_pIDirect3DDevice9->SetIndices(pIndexData);
    }

    HRESULT WINAPI SetTexture(DWORD Stage, IDirect3DBaseTexture9* pTexture) override
    {
      if (Stage < kSamplers)
      {
        this->textures_[Stage] = pTexture;
        if (this->inScene_) return D3D_OK;
      }

      return this->m_pIDirect3DDevice9->SetTexture(Stage, pTexture);
    }

    HRESULT WINAPI SetSamplerState(DWORD Sampler, D3DSAMPLERSTATETYPE Type, DWORD Value) override
    {
      if (Sampler < kSamplers && Type < kSamplerStates)
      {
        this->samplerStates_[Sampler][Type] = Value;
        this->samplerStateSet_[Sampler][Type] = true;
        if (this->inScene_)
        {
          if (static_cast<int>(Sampler) == this->currentSampler_) this->currentSampler_ = -1;
          return D3D_OK;
        }
      }

      return this->m_pIDirect3DDevice9->SetSamplerState(Sampler, Type, Value);
    }

    HRESULT WINAPI SetRenderState(D3DRENDERSTATETYPE State, DWORD Value) override
    {
      if (static_cast<UINT>(State) < kRenderStates) this->renderStates_[State] = Value;
      return this->m_pIDirect3DDevice9->SetRenderState(State, Value);
    }

    HRESULT WINAPI SetRenderTarget(DWORD RenderTargetIndex, IDirect3DSurface9* pRenderTarget) override
    {
      if (RenderTargetIndex < kTargets)
      {
        this->targets_[RenderTargetIndex] = pRenderTarget;
        if (RenderTargetIndex == 0)
        {
          // Setting the target also sets the viewport to all of it.
          //
          this->fullSizeTarget_ = false;
          D3DSURFACE_DESC desc;
          if (pRenderTarget && SUCCEEDED(pRenderTarget->GetDesc(&desc)))
          {
            this->fullSizeTarget_ = desc.Width == this->backBufferDesc_.Width && desc.Height == this->backBufferDesc_.Height;
            this->viewport_ = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
          }
        }

        if (this->inScene_) return D3D_OK;
      }

      return this->m_pIDirect3DDevice9->SetRenderTarget(RenderTargetIndex, pRenderTarget);
    }

    HRESULT WINAPI SetDepthStencilSurface(IDirect3DSurface9* pNewZStencil) override
    {
      this->depthStencil_ = pNewZStencil;
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->SetDepthStencilSurface(pNewZStencil);
    }

    HRESULT WINAPI SetViewport(CONST D3DVIEWPORT9* pViewport) override
    {
      this->viewport_ = *pViewport;
      return this->m_pIDirect3DDevice9->SetViewport(pViewport);
    }

    HRESULT WINAPI Clear(DWORD Count, CONST D3DRECT* pRects, DWORD Flags, D3DCOLOR Color, float Z, DWORD Stencil) override
    {
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->Clear(Count, pRects, Flags, Color, Z, Stencil);
    }

    HRESULT WINAPI StretchRect(IDirect3DSurface9* pSourceSurface, CONST RECT* pSourceRect, IDirect3DSurface9* pDestSurface, CONST RECT* pDestRect, D3DTEXTUREFILTERTYPE Filter) override
    {
      if (this->inScene_) return D3D_OK;
      return this->m_pIDirect3DDevice9->StretchRect(pSourceSurface, pSourceRect, pDestSurface, pDestRect, Filter);
    }

    HRESULT WINAPI DrawPrimitive(D3DPRIMITIVETYPE PrimitiveType, UINT StartVertex, UINT PrimitiveCount) override
    {
      if (this->inScene_) return D3D_OK;
      this->StartOverlay();
      return this->m_pIDirect3DDevice9->DrawPrimitive(PrimitiveType, StartVertex, PrimitiveCount);
    }

    HRESULT WINAPI DrawPrimitiveUP(D3DPRIMITIVETYPE PrimitiveType, UINT PrimitiveCount, CONST void* pVertexStreamZeroData, UINT VertexStreamZeroStride) override
    {
      if (this->inScene_) return D3D_OK;
      this->StartOverlay();
      return this->m_pIDirect3DDevice9->DrawPrimitiveUP(PrimitiveType, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride);
    }

    HRESULT WINAPI DrawIndexedPrimitive(D3DPRIMITIVETYPE PrimitiveType, INT BaseVertexIndex, UINT MinVertexIndex, UINT NumVertices, UINT StartIndex, UINT PrimitiveCount) override
    {
      if (this->inScene_)
      {
        this->DrawConverted(PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, StartIndex, PrimitiveCount);
        return D3D_OK;
      }

      this->StartOverlay();
      return this->m_pIDirect3DDevice9->DrawIndexedPrimitive(PrimitiveType, BaseVertexIndex, MinVertexIndex, NumVertices, StartIndex, PrimitiveCount);
    }

  private:
    struct ConvertedBuffer
    {
      IDirect3DVertexBuffer9* converted;

      // How many entries, this one included, reference the source buffer.
      //
      ULONG references;
    };

    void GetBackBufferPointer()
    {
      if (SUCCEEDED(this->m_pIDirect3DDevice9->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &this->backBuffer_)))
      {
        this->backBuffer_->GetDesc(&this->backBufferDesc_);

        // The swap chain keeps it alive, and our reference would make the
        // next reset fail.
        //
        this->backBuffer_->Release();
        this->targets_[0] = this->backBuffer_;
        this->fullSizeTarget_ = true;
        this->viewport_ = { 0, 0, this->backBufferDesc_.Width, this->backBufferDesc_.Height, 0.0f, 1.0f };
      }
    }

    void ReleaseResources()
    {
      for (auto& [key, entry] : this->buffers_)
      {
        if (entry.converted) entry.converted->Release();
        key.buffer->Release();
      }
      this->buffers_.clear();

      if (this->ring_) this->ring_->Release();
      this->ring_ = nullptr;

      if (this->indexRing_) this->indexRing_->Release();
      this->indexRing_ = nullptr;

      this->ReleaseSky();
    }

    void ReleaseSky()
    {
      for (auto*& face : this->skyFaces_)
      {
        if (face) face->Release();
        face = nullptr;
      }

      if (this->sky_) this->sky_->Release();
      this->sky_ = nullptr;
    }

    // Hand the device all the state that we changed or held back.
    //
    void RestoreState()
    {
      auto* device = this->m_pIDirect3DDevice9;

      const auto viewport = this->viewport_;
      for (UINT i = 0; i < kTargets; ++i)
        if (i == 0 || this->targets_[i]) device->SetRenderTarget(i, this->targets_[i]);
      device->SetDepthStencilSurface(this->depthStencil_);
      device->SetViewport(&viewport);

      for (UINT i = 0; i < kSamplers; ++i)
      {
        device->SetTexture(i, this->textures_[i]);
        for (UINT type = 1; type < kSamplerStates; ++type)
          if (this->samplerStateSet_[i][type]) device->SetSamplerState(i, static_cast<D3DSAMPLERSTATETYPE>(type), this->samplerStates_[i][type]);
      }

      device->SetVertexDeclaration(this->declaration_);
      device->SetVertexShader(this->vertexShader_);
      device->SetPixelShader(this->pixelShader_);
      for (UINT i = 0; i < kStreams; ++i)
        device->SetStreamSource(i, this->streams_[i].buffer, this->streams_[i].offset, this->streams_[i].stride);
    }

    // Make Remix render the scene now, so that what follows ends up on top.
    //
    // It does so at the first draw call that looks like user interface,
    // which is one with an orthographic projection that doesn't write
    // depth. The game draws its own with shaders, where Remix can't tell. So
    // give it one that has no visible effect.
    //
    void StartOverlay()
    {
      if (!this->sceneDrawn_ || this->targets_[0] != this->backBuffer_) return;
      this->sceneDrawn_ = false;

      static constexpr D3DRENDERSTATETYPE changed[] =
      {
        D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
        D3DRS_COLORWRITEENABLE, D3DRS_ALPHATESTENABLE, D3DRS_STENCILENABLE,
      };

      DWORD previous[std::size(changed)];
      auto* device = this->m_pIDirect3DDevice9;
      for (std::size_t i = 0; i < std::size(changed); ++i) device->GetRenderState(changed[i], &previous[i]);

      device->SetRenderState(D3DRS_ZWRITEENABLE, FALSE);
      device->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
      device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_ZERO);
      device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_ONE);
      device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
      device->SetRenderState(D3DRS_COLORWRITEENABLE, 0xF);
      device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
      device->SetRenderState(D3DRS_STENCILENABLE, FALSE);

      const D3DMATRIX identity = Identity();
      device->SetTransform(D3DTS_WORLD, &identity);
      device->SetTransform(D3DTS_VIEW, &identity);
      device->SetTransform(D3DTS_PROJECTION, &identity);
      device->SetVertexShader(nullptr);
      device->SetPixelShader(nullptr);
      for (UINT i = 0; i < kSamplers; ++i) device->SetTexture(i, nullptr);

      const Vertex triangle[3] =
      {
        { { 0.0f, 0.0f, 0.5f }, { 0.0f, 0.0f, 1.0f }, 0, { 0.0f, 0.0f } },
        { { 0.01f, 0.0f, 0.5f }, { 0.0f, 0.0f, 1.0f }, 0, { 0.0f, 0.0f } },
        { { 0.0f, 0.01f, 0.5f }, { 0.0f, 0.0f, 1.0f }, 0, { 0.0f, 0.0f } },
      };
      device->SetFVF(kVertexFormat);
      device->DrawPrimitiveUP(D3DPT_TRIANGLELIST, 1, triangle, sizeof(Vertex));

      for (std::size_t i = 0; i < std::size(changed); ++i) device->SetRenderState(changed[i], previous[i]);
      this->RestoreState();
    }

    bool GetLayout(VertexLayout& layout)
    {
      D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1];
      UINT count = 0;
      if (!this->declaration_ || FAILED(this->declaration_->GetDeclaration(nullptr, &count)) || count > std::size(elements)) return false;
      if (FAILED(this->declaration_->GetDeclaration(elements, &count))) return false;

      for (UINT i = 0; i < count && elements[i].Stream != 0xFF; ++i)
      {
        const auto& element = elements[i];
        if (element.Stream != 0 || element.UsageIndex != 0) continue;

        switch (element.Usage)
        {
        case D3DDECLUSAGE_POSITION:
          if (element.Type == D3DDECLTYPE_FLOAT3 || element.Type == D3DDECLTYPE_FLOAT4) layout.position = element.Offset;
          break;
        case D3DDECLUSAGE_NORMAL:
          layout.normal = element.Offset;
          layout.normalType = element.Type;
          break;
        case D3DDECLUSAGE_COLOR:
          layout.color = element.Offset;
          layout.colorType = element.Type;
          break;
        case D3DDECLUSAGE_TEXCOORD:
          // The world has the lightmap's in the other two floats. Models have
          // two halves that the shader unpacks by itself.
          //
          if (element.Type == D3DDECLTYPE_FLOAT2 || element.Type == D3DDECLTYPE_FLOAT4 || element.Type == D3DDECLTYPE_FLOAT16_2 || element.Type == D3DDECLTYPE_UBYTE4)
          {
            layout.texCoord = element.Offset;
            layout.texCoordType = element.Type;
          }
          break;
        default:
          break;
        }
      }

      return layout.position >= 0;
    }

    // Lock room for some vertices that are only used once and return the index
    // of the first one in the ring buffer.
    //
    Vertex* LockRing(UINT count, UINT& start)
    {
      const UINT size = count * sizeof(Vertex);
      if (!size || size > kRingSize) return nullptr;
      if (!this->ring_ && FAILED(this->m_pIDirect3DDevice9->CreateVertexBuffer(kRingSize, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &this->ring_, nullptr))) return nullptr;

      DWORD flags = D3DLOCK_NOOVERWRITE;
      if (this->ringOffset_ + size > kRingSize)
      {
        this->ringOffset_ = 0;
        flags = D3DLOCK_DISCARD;
      }

      void* out;
      if (FAILED(this->ring_->Lock(this->ringOffset_, size, &out, flags))) return nullptr;

      start = this->ringOffset_ / sizeof(Vertex);
      this->ringOffset_ += size;
      return static_cast<Vertex*>(out);
    }

    // Some effects fade with the angle that they are seen at, and the vertex
    // shader works that out. So do the same to the converted vertices.
    //
    void ApplyFalloff(const VertexShaderInfo& info, Vertex* vertices, UINT count) const
    {
      if (info.world < 0 || info.falloffParms < 0 || info.falloffBeginColor < 0 || info.falloffEndColor < 0) return;

      const D3DMATRIX world = MatrixFromRegisters(&this->constants_[info.world]);
      const float* parms = this->constants_[info.falloffParms];
      const float* begin = this->constants_[info.falloffBeginColor];
      const float* end = this->constants_[info.falloffEndColor];

      for (UINT i = 0; i < count; ++i)
      {
        auto& vertex = vertices[i];

        // The world matrix is relative to the camera.
        //
        float dot = 0.0f, square = 0.0f;
        for (int column = 0; column < 3; ++column)
        {
          float position = world.m[3][column], normal = 0.0f;
          for (int row = 0; row < 3; ++row)
          {
            position += vertex.position[row] * world.m[row][column];
            normal += vertex.normal[row] * world.m[row][column];
          }
          dot += position * normal;
          square += position * position;
        }

        const float facing = square > 0.0f ? dot * dot / square : 0.0f;
        const float amount = std::clamp(facing * parms[2] + parms[3], 0.0f, 1.0f);

        const auto scale = [&](int shift, float by)
        {
          const float value = static_cast<float>((vertex.color >> shift) & 0xFF) * by;
          return static_cast<D3DCOLOR>(std::clamp(value, 0.0f, 255.0f)) << shift;
        };
        vertex.color = scale(24, amount)
          | scale(16, end[0] + (begin[0] - end[0]) * amount)
          | scale(8, end[1] + (begin[1] - end[1]) * amount)
          | scale(0, end[2] + (begin[2] - end[2]) * amount);
      }
    }

    // Point stream 0 at a converted copy of the vertices and return the base
    // vertex to use with it.
    //
    bool BindVertices(const VertexShaderInfo& info, INT& baseVertex, UINT minVertex, UINT vertexCount)
    {
      const auto& stream = this->streams_[0];
      VertexLayout layout;
      if (!stream.buffer || !stream.stride || !this->GetLayout(layout)) return false;

      bool dynamic;
      {
        std::lock_guard _(this->mutex_);
        dynamic = this->dynamicBuffers_.contains(stream.buffer);
      }

      auto* device = this->m_pIDirect3DDevice9;
      if (dynamic)
      {
        ++this->stats_.dynamic;

        const auto first = static_cast<INT64>(stream.offset) + (static_cast<INT64>(baseVertex) + minVertex) * stream.stride;
        if (first < 0) return false;

        void* in;
        if (FAILED(stream.buffer->Lock(static_cast<UINT>(first), vertexCount * stream.stride, &in, D3DLOCK_READONLY))) return false;

        UINT start;
        Vertex* const out = this->LockRing(vertexCount, start);
        if (out)
        {
          for (UINT i = 0; i < vertexCount; ++i)
            ConvertVertex(static_cast<const BYTE*>(in) + i * stream.stride, layout, out[i]);
          this->ApplyFalloff(info, out, vertexCount);
          this->ring_->Unlock();
        }
        stream.buffer->Unlock();
        if (!out) return false;

        device->SetStreamSource(0, this->ring_, 0, sizeof(Vertex));
        baseVertex = static_cast<INT>(start) - static_cast<INT>(minVertex);
        return true;
      }

      // Models share big buffers at any offset, so convert the whole buffer
      // once and turn the offset into a base vertex.
      //
      const BufferKey key{ stream.buffer, stream.offset % stream.stride, stream.stride, layout };
      auto entry = this->buffers_.find(key);
      if (entry == this->buffers_.end())
      {
        entry = this->buffers_.emplace(key, ConvertedBuffer{ this->Convert(key), 1 }).first;
        stream.buffer->AddRef();

        ULONG references = 0;
        for (const auto& [other, _] : this->buffers_) references += other.buffer == stream.buffer;
        for (auto& [other, converted] : this->buffers_)
          if (other.buffer == stream.buffer) converted.references = references;
      }

      if (!entry->second.converted) return false;

      device->SetStreamSource(0, entry->second.converted, 0, sizeof(Vertex));
      baseVertex += static_cast<INT>(stream.offset / stream.stride);
      return true;
    }

    // Tell Remix that the bound texture is a particle's. It only fades and
    // lights those as such, and knows them by the hash of the first level.
    //
    void AddParticle()
    {
      auto* texture = this->currentTexture_;
      if (!SetConfigVariable || !texture || texture->GetType() != D3DRTYPE_TEXTURE) return;
      {
        std::lock_guard _(this->mutex_);
        if (!this->particles_.insert(texture).second) return;
      }

      auto* image = static_cast<IDirect3DTexture9*>(texture);
      D3DSURFACE_DESC desc;
      D3DLOCKED_RECT rect;
      if (FAILED(image->GetLevelDesc(0, &desc)) || FAILED(image->LockRect(0, &rect, nullptr, D3DLOCK_READONLY))) return;

      const auto hash = XXH3_64bits(rect.pBits, static_cast<std::size_t>(rect.Pitch) * GetRows(desc));
      image->UnlockRect(0);

      if (!this->particleHashes_.insert(hash).second) return;

      std::string value;
      for (const auto entry : this->particleHashes_) value += std::format("{}0x{:016X}", value.empty() ? "" : ", ", entry);
      SetConfigVariable("rtx.particleTextures", value.c_str());
    }

    // Narrow a draw call from a dynamic index buffer down to the vertices that
    // it uses, as the game passes the whole buffer. If it's made of blended
    // quads, also switch to a copy of the indices that Remix understands.
    //
    void PrepareIndices(D3DPRIMITIVETYPE type, UINT& minVertex, UINT& vertexCount, UINT& startIndex, UINT primitiveCount)
    {
      if (type != D3DPT_TRIANGLELIST || !primitiveCount) return;
      {
        std::lock_guard _(this->mutex_);
        if (!this->dynamicIndexBuffers_.contains(this->indices_)) return;
      }

      const UINT count = primitiveCount * 3;
      void* data;
      if (FAILED(this->indices_->Lock(startIndex * sizeof(std::uint16_t), count * sizeof(std::uint16_t), &data, D3DLOCK_READONLY))) return;

      const auto* in = static_cast<const std::uint16_t*>(data);
      const auto [min, max] = std::minmax_element(in, in + count);
      minVertex = *min;
      vertexCount = *max - *min + 1u;

      bool quads = this->renderStates_[D3DRS_ALPHABLENDENABLE] && count % 6 == 0;
      this->quads_.resize(count);
      for (UINT i = 0; quads && i < count; i += 6) quads = ReorderQuad(in + i, &this->quads_[i]);
      this->indices_->Unlock();

      const UINT size = count * sizeof(std::uint16_t);
      if (!quads || size > kIndexRingSize) return;

      auto* device = this->m_pIDirect3DDevice9;
      if (!this->indexRing_ && FAILED(device->CreateIndexBuffer(kIndexRingSize, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &this->indexRing_, nullptr))) return;

      DWORD flags = D3DLOCK_NOOVERWRITE;
      if (this->indexRingOffset_ + size > kIndexRingSize)
      {
        this->indexRingOffset_ = 0;
        flags = D3DLOCK_DISCARD;
      }

      void* out;
      if (FAILED(this->indexRing_->Lock(this->indexRingOffset_, size, &out, flags))) return;
      std::memcpy(out, this->quads_.data(), size);
      this->indexRing_->Unlock();

      startIndex = this->indexRingOffset_ / sizeof(std::uint16_t);
      this->indexRingOffset_ += size;
      device->SetIndices(this->indexRing_);
      this->AddParticle();
      ++this->stats_.quads;
    }

    IDirect3DVertexBuffer9* Convert(const BufferKey& key)
    {
      D3DVERTEXBUFFER_DESC desc;
      if (FAILED(key.buffer->GetDesc(&desc)) || desc.Size < key.offset + key.stride) return nullptr;

      const UINT count = (desc.Size - key.offset) / key.stride;

      IDirect3DVertexBuffer9* converted;
      if (FAILED(this->m_pIDirect3DDevice9->CreateVertexBuffer(count * sizeof(Vertex), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &converted, nullptr))) return nullptr;

      void* in;
      if (FAILED(key.buffer->Lock(0, 0, &in, D3DLOCK_READONLY)))
      {
        Logger::Warning(Game::CON_CHANNEL_GFX, "remix: couldn't read a vertex buffer of {} bytes\n", desc.Size);
        converted->Release();
        return nullptr;
      }

      void* out;
      if (SUCCEEDED(converted->Lock(0, 0, &out, 0)))
      {
        for (UINT i = 0; i < count; ++i)
          ConvertVertex(static_cast<const BYTE*>(in) + key.offset + i * key.stride, key.layout, static_cast<Vertex*>(out)[i]);
        converted->Unlock();
      }
      key.buffer->Unlock();

      return converted;
    }

    // Work out the world and projection matrices from the constants that the
    // game gave the vertex shader.
    //
    // The shaders work relative to the camera to keep precision: the world
    // matrix has the camera's position subtracted and the view projection
    // matrix only rotates. Remix needs the real world matrix, or everything
    // would seem to move whenever the camera does. So add the position back
    // and take the rotation out of the projection.
    //
    // Going through the constants instead of the view's own projection gets
    // us the weapon in hand too, which has a different field of view.
    //
    bool GetTransforms(VertexShaderInfo& info, D3DMATRIX& world, D3DMATRIX& projection)
    {
      {
        std::lock_guard _(this->mutex_);
        const auto entry = this->vertexShaders_.find(this->vertexShader_);
        if (entry == this->vertexShaders_.end()) return false;
        info = entry->second;
      }

      world = Identity();
      int index = info.viewProjection;
      if (index >= 0)
      {
        if (info.world >= 0) world = MatrixFromRegisters(&this->constants_[info.world]);
      }
      else
      {
        index = info.worldViewProjection;
      }

      if (index < 0 || index + 4 > static_cast<int>(kConstants)) return false;

      for (int i = 0; i < 3; ++i)
      {
        world.m[i][3] = 0.0f;
        world.m[3][i] += this->origin_[i];
      }
      world.m[3][3] = 1.0f;

      const D3DMATRIX viewProjection = MatrixFromRegisters(&this->constants_[index]);
      for (int row = 0; row < 4; ++row)
      {
        for (int column = 0; column < 4; ++column)
        {
          projection.m[row][column] = row == 3 ? viewProjection.m[3][column] : 0.0f;
          for (int i = 0; row < 3 && i < 3; ++i)
            projection.m[row][column] += this->view_.m[i][row] * viewProjection.m[i][column];
        }
      }

      return true;
    }

    void BindColorMap()
    {
      int sampler = -1;
      {
        std::lock_guard _(this->mutex_);
        const auto entry = this->pixelShaders_.find(this->pixelShader_);
        if (entry != this->pixelShaders_.end()) sampler = entry->second.colorMap;
      }

      if (sampler < 0) ++this->stats_.untextured;

      auto* device = this->m_pIDirect3DDevice9;
      auto* texture = sampler < 0 ? nullptr : this->textures_[sampler];
      if (texture != this->currentTexture_)
      {
        device->SetTexture(0, texture);
        this->currentTexture_ = texture;
      }

      if (sampler >= 0 && sampler != this->currentSampler_)
      {
        for (UINT type = 1; type < kSamplerStates; ++type)
          if (this->samplerStateSet_[sampler][type]) device->SetSamplerState(0, static_cast<D3DSAMPLERSTATETYPE>(type), this->samplerStates_[sampler][type]);
        this->currentSampler_ = sampler;
      }
    }

    void DrawConverted(D3DPRIMITIVETYPE type, INT baseVertex, UINT minVertex, UINT vertexCount, UINT startIndex, UINT primitiveCount)
    {
      if ((this->renderStates_[D3DRS_COLORWRITEENABLE] & 7) != 7) { ++this->stats_.noColorWrite; return; }
      if (!this->fullSizeTarget_) { ++this->stats_.otherTarget; return; }

      // The sky's matrices aren't relative to the camera, so do it first.
      //
      this->BindColorMap();
      if (this->currentTexture_ && this->currentTexture_->GetType() == D3DRTYPE_CUBETEXTURE)
      {
        this->DrawSky(static_cast<IDirect3DCubeTexture9*>(this->currentTexture_));
        return;
      }

      VertexShaderInfo info;
      D3DMATRIX world, projection;
      if (!this->GetTransforms(info, world, projection)) { ++this->stats_.noMatrix; return; }

      // Remix would take a flat projection for the start of the user
      // interface and stop looking at the scene.
      //
      if (std::fabs(projection.m[3][3]) > 0.5f) { ++this->stats_.orthographic; return; }

      auto* device = this->m_pIDirect3DDevice9;
      device->SetTransform(D3DTS_PROJECTION, &projection);

      this->PrepareIndices(type, minVertex, vertexCount, startIndex, primitiveCount);
      if (!this->BindVertices(info, baseVertex, minVertex, vertexCount))
      {
        device->SetIndices(this->indices_);
        ++this->stats_.noVertices;
        return;
      }

      this->SubmitLights();

      device->SetTransform(D3DTS_WORLD, &world);
      device->DrawIndexedPrimitive(type, baseVertex, minVertex, vertexCount, startIndex, primitiveCount);
      device->SetIndices(this->indices_);
      ++this->stats_.converted;
    }

    // The faces of the sky as textures of their own, as Remix doesn't
    // support cube maps.
    //
    void CopySky(IDirect3DCubeTexture9* cube)
    {
      this->ReleaseSky();
      this->sky_ = cube;
      cube->AddRef();

      D3DSURFACE_DESC desc;
      if (FAILED(cube->GetLevelDesc(0, &desc))) return;

      const UINT rows = GetRows(desc);

      for (UINT i = 0; i < 6; ++i)
      {
        D3DLOCKED_RECT in, out;
        if (FAILED(cube->LockRect(static_cast<D3DCUBEMAP_FACES>(i), 0, &in, nullptr, D3DLOCK_READONLY)))
        {
          Logger::Warning(Game::CON_CHANNEL_GFX, "remix: couldn't read the sky\n");
          return;
        }

        IDirect3DTexture9* face;
        if (SUCCEEDED(this->m_pIDirect3DDevice9->CreateTexture(desc.Width, desc.Height, 1, 0, desc.Format, D3DPOOL_MANAGED, &face, nullptr)))
        {
          if (SUCCEEDED(face->LockRect(0, &out, nullptr, 0)))
          {
            const auto pitch = static_cast<std::size_t>(std::min(in.Pitch, out.Pitch));
            for (UINT row = 0; row < rows; ++row)
              std::memcpy(static_cast<BYTE*>(out.pBits) + row * out.Pitch, static_cast<const BYTE*>(in.pBits) + row * in.Pitch, pitch);
            face->UnlockRect(0);
          }
          this->skyFaces_[i] = face;
        }
        cube->UnlockRect(static_cast<D3DCUBEMAP_FACES>(i), 0);
      }
    }

    // Draw the sky as a box around the camera. Remix recognizes it by the
    // viewport that puts it at the far end of the depth range.
    //
    void DrawSky(IDirect3DCubeTexture9* cube)
    {
      if (this->skyDrawn_) return;
      this->skyDrawn_ = true;

      if (cube != this->sky_) this->CopySky(cube);

      // Which way a face looks, and which way its u and v go.
      //
      static constexpr float axes[6][3][3] =
      {
        { { 1, 0, 0 }, { 0, 0, -1 }, { 0, -1, 0 } },
        { { -1, 0, 0 }, { 0, 0, 1 }, { 0, -1, 0 } },
        { { 0, 1, 0 }, { 1, 0, 0 }, { 0, 0, 1 } },
        { { 0, -1, 0 }, { 1, 0, 0 }, { 0, 0, -1 } },
        { { 0, 0, 1 }, { 1, 0, 0 }, { 0, -1, 0 } },
        { { 0, 0, -1 }, { -1, 0, 0 }, { 0, -1, 0 } },
      };

      constexpr float size = 5000.0f;

      auto* device = this->m_pIDirect3DDevice9;
      D3DMATRIX world = Identity();
      for (int i = 0; i < 3; ++i) world.m[3][i] = this->origin_[i];
      device->SetTransform(D3DTS_WORLD, &world);
      device->SetTransform(D3DTS_PROJECTION, &this->projection_);

      auto viewport = this->viewport_;
      viewport.MinZ = viewport.MaxZ = 1.0f;
      device->SetViewport(&viewport);

      // The sky isn't ray traced but drawn, with whatever vertex shader was
      // used last: Remix doesn't go back to its own when we unset the game's,
      // only when a state changes that its own depends on. So change one.
      //
      device->SetRenderState(D3DRS_NORMALIZENORMALS, TRUE);
      device->SetRenderState(D3DRS_NORMALIZENORMALS, FALSE);

      device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
      device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
      device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);

      for (int face = 0; face < 6; ++face)
      {
        if (!this->skyFaces_[face]) continue;

        // Not DrawPrimitiveUP(), as Remix lets go of its vertices before it
        // draws the sky.
        //
        UINT start;
        Vertex* const corners = this->LockRing(4, start);
        if (!corners) break;

        for (int corner = 0; corner < 4; ++corner)
        {
          const float u = static_cast<float>(corner & 1);
          const float v = static_cast<float>(corner >> 1);
          for (int i = 0; i < 3; ++i)
          {
            corners[corner].position[i] = size * (axes[face][0][i] + (u * 2.0f - 1.0f) * axes[face][1][i] + (v * 2.0f - 1.0f) * axes[face][2][i]);
            corners[corner].normal[i] = -axes[face][0][i];
          }
          corners[corner].color = 0xFFFFFFFF;
          corners[corner].texCoord[0] = u;
          corners[corner].texCoord[1] = v;
        }

        this->ring_->Unlock();

        device->SetTexture(0, this->skyFaces_[face]);
        device->SetStreamSource(0, this->ring_, 0, sizeof(Vertex));
        device->DrawPrimitive(D3DPT_TRIANGLESTRIP, start, 2);
        ++this->stats_.sky;
      }

      device->SetRenderState(D3DRS_CULLMODE, this->renderStates_[D3DRS_CULLMODE]);
      device->SetViewport(&this->viewport_);
      this->currentTexture_ = nullptr;
      device->SetTexture(0, nullptr);
      this->currentSampler_ = -1;
    }

    void AddLight(int type, const float* color, const float* dir, const float* origin, float radius, float cosOuter, float cosInner)
    {
      const float scale = RRemixLightScale.get<float>();

      D3DLIGHT9 light{};
      light.Diffuse = { color[0] * scale, color[1] * scale, color[2] * scale, 1.0f };
      if (std::max({ color[0], color[1], color[2] }) <= 0.0f) return;

      // The game's directions point towards the light.
      //
      light.Direction = { -dir[0], -dir[1], -dir[2] };
      light.Position = { origin[0], origin[1], origin[2] };

      if (type == Game::GFX_LIGHT_TYPE_DIR)
      {
        light.Type = D3DLIGHT_DIRECTIONAL;
      }
      else
      {
        if (radius <= 0.0f) return;

        light.Type = type == Game::GFX_LIGHT_TYPE_OMNI ? D3DLIGHT_POINT : D3DLIGHT_SPOT;
        light.Range = radius;
        light.Attenuation0 = 1.0f;
        light.Attenuation2 = 25.0f / (radius * radius);
        light.Falloff = 1.0f;
        light.Phi = 2.0f * std::acos(std::clamp(cosOuter, -1.0f, 1.0f));
        light.Theta = std::min(light.Phi, 2.0f * std::acos(std::clamp(cosInner, -1.0f, 1.0f)));
      }

      this->lights_.push_back(light);
    }

    void CollectLights()
    {
      this->lights_.clear();
      this->nextLight_ = 0;
      if (!RRemixLights.get<bool>()) return;

      const auto* world = Game::DB_XAssetPool[Game::XAssetType::ASSET_TYPE_COMWORLD].comWorld;
      if (world && world->isInUse && world->primaryLights)
      {
        for (unsigned int i = 0; i < world->primaryLightCount; ++i)
        {
          const auto& light = world->primaryLights[i];
          if (light.type == Game::GFX_LIGHT_TYPE_NONE) continue;
          this->AddLight(light.type, light.color, light.dir, light.origin, light.radius, light.cosHalfFovOuter, light.cosHalfFovInner);
        }
      }

      // Muzzle flashes, explosions and the like.
      //
      const auto count = std::min<unsigned int>(Game::scene->addedLightCount, std::size(Game::scene->addedLight));
      for (unsigned int i = 0; i < count; ++i)
      {
        const auto& light = Game::scene->addedLight[i];
        if (light.type == Game::GFX_LIGHT_TYPE_NONE || light.type == Game::GFX_LIGHT_TYPE_DIR) continue;
        this->AddLight(light.type, light.color, light.dir, light.origin, light.radius, light.cosHalfFovOuter, light.cosHalfFovInner);
      }

      this->stats_.lights = static_cast<int>(this->lights_.size());
    }

    // Direct3D only has a few light slots, but Remix keeps the lights of
    // every draw call. So hand over the next few with each until it has
    // them all.
    //
    void SubmitLights()
    {
      if (this->nextLight_ >= this->lights_.size()) return;

      auto* device = this->m_pIDirect3DDevice9;
      for (UINT slot = 0; slot < kLightSlots; ++slot)
      {
        const bool enable = this->nextLight_ < this->lights_.size();
        if (enable) device->SetLight(slot, &this->lights_[this->nextLight_++]);
        device->LightEnable(slot, enable);
      }
    }

    // Shaders and buffers are created while loading, on another thread.
    //
    std::mutex mutex_;
    std::unordered_map<IDirect3DVertexShader9*, VertexShaderInfo> vertexShaders_;
    std::unordered_map<IDirect3DPixelShader9*, PixelShaderInfo> pixelShaders_;
    std::unordered_set<IDirect3DVertexBuffer9*> dynamicBuffers_;
    std::unordered_set<IDirect3DIndexBuffer9*> dynamicIndexBuffers_;
    std::unordered_set<IDirect3DBaseTexture9*> particles_;

    // What the game set last.
    //
    IDirect3DVertexShader9* vertexShader_ = nullptr;
    IDirect3DPixelShader9* pixelShader_ = nullptr;
    IDirect3DVertexDeclaration9* declaration_ = nullptr;
    IDirect3DSurface9* targets_[kTargets]{};
    IDirect3DSurface9* depthStencil_ = nullptr;
    IDirect3DBaseTexture9* textures_[kSamplers]{};
    Stream streams_[kStreams]{};
    IDirect3DIndexBuffer9* indices_ = nullptr;
    D3DVIEWPORT9 viewport_{};
    DWORD samplerStates_[kSamplers][kSamplerStates]{};
    bool samplerStateSet_[kSamplers][kSamplerStates]{};
    DWORD renderStates_[kRenderStates]{};
    float constants_[kConstants][4]{};
    bool fullSizeTarget_ = false;

    // The scene being drawn.
    //
    bool inScene_ = false;
    bool sceneDrawn_ = false;
    bool skyDrawn_ = false;
    D3DMATRIX view_{};
    D3DMATRIX projection_{};
    float origin_[3]{};
    IDirect3DBaseTexture9* currentTexture_ = nullptr;
    int currentSampler_ = -1;
    std::vector<D3DLIGHT9> lights_;
    std::size_t nextLight_ = 0;

    IDirect3DSurface9* backBuffer_ = nullptr;
    D3DSURFACE_DESC backBufferDesc_{};

    std::map<BufferKey, ConvertedBuffer> buffers_;
    IDirect3DVertexBuffer9* ring_ = nullptr;
    UINT ringOffset_ = 0;
    IDirect3DIndexBuffer9* indexRing_ = nullptr;
    UINT indexRingOffset_ = 0;
    std::vector<std::uint16_t> quads_;
    std::set<std::uint64_t> particleHashes_;

    IDirect3DCubeTexture9* sky_ = nullptr;
    IDirect3DTexture9* skyFaces_[6]{};

    unsigned int frame_ = 0;
    Stats stats_{};
    Stats lastStats_{};
  };

  class Remix::Interface : public D3D9Ex::D3D9
  {
  public:
    using D3D9::D3D9;

    HRESULT WINAPI CreateDevice(UINT Adapter, D3DDEVTYPE DeviceType, HWND hFocusWindow, DWORD BehaviorFlags, D3DPRESENT_PARAMETERS* pPresentationParameters, IDirect3DDevice9** ppReturnedDeviceInterface) override
    {
      const HRESULT result = this->m_pIDirect3D9->CreateDevice(Adapter, DeviceType, hFocusWindow, BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface);
      if (SUCCEEDED(result)) *ppReturnedDeviceInterface = RemixDevice = new Device(*ppReturnedDeviceInterface);

      return result;
    }
  };

  bool Remix::IsEnabled()
  {
    static const bool enabled = Flags::HasFlag("remix");
    return enabled;
  }

  IDirect3D9* Remix::CreateD3D9(UINT sdk)
  {
    // The game links to the system's d3d9.dll, so that name is taken and we
    // have to load Remix by its full path. What it loads in turn is only
    // looked for next to our executable, so add its folder to the search.
    //
    wchar_t path[MAX_PATH];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (!length || length == MAX_PATH) return nullptr;

    const auto library = std::filesystem::path(path).parent_path() / L"remix" / L"d3d9.dll";
    SetDllDirectoryW(library.parent_path().c_str());
    const HMODULE module = LoadLibraryExW(library.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!module)
    {
      Logger::Warning(Game::CON_CHANNEL_GFX, "Couldn't load RTX Remix from {} (error {})\n", library.string(), GetLastError());
      return nullptr;
    }

    const auto initialize = reinterpret_cast<int(WINAPI*)(const InitializeInfo*, RemixInterface*)>(reinterpret_cast<void*>(GetProcAddress(module, "remixapi_InitializeLibrary")));
    const InitializeInfo info{ kInitializeInfoType, nullptr, kApiVersion };
    RemixInterface remix{};
    if (initialize && !initialize(&info, &remix)) SetConfigVariable = remix.setConfigVariable;
    else Logger::Warning(Game::CON_CHANNEL_GFX, "remix: this version doesn't have the API we know, so smoke and dust won't look right\n");

    const auto create = reinterpret_cast<decltype(&Direct3DCreate9)>(reinterpret_cast<void*>(GetProcAddress(module, "Direct3DCreate9")));
    IDirect3D9* const original = create ? create(sdk) : nullptr;
    return original ? new Interface(original) : nullptr;
  }

  void Remix::RB_DrawScene_Hk(const Game::GfxViewInfo* viewInfo)
  {
    if (!RemixDevice)
    {
      RB_DrawScene(viewInfo);
      return;
    }

    RemixDevice->BeginScene3D(viewInfo);
    RB_DrawScene(viewInfo);
    RemixDevice->EndScene3D();
  }

  void Remix::RB_SkipPass_Hk()
  {
  }

  Remix::Remix()
  {
    if (Dedicated::IsEnabled() || !IsEnabled()) return;

    RRemixLights = Dvar::Register<bool>("r_remixLights", true, Game::DVAR_ARCHIVE, "Give the map's lights and dynamic lights to RTX Remix");
    RRemixLightScale = Dvar::Register<float>("r_remixLightScale", 1.0f, 0.0f, 1000.0f, Game::DVAR_ARCHIVE, "Scale the brightness of the lights given to RTX Remix");

    RB_DrawScene = Utils::Hook::Detour(0x140073940, 6, RB_DrawScene_Hk);

    // Remix does its own shadows, lighting and post processing. These would
    // only draw the scene again or draw over it.
    //
    Utils::Hook::Detour(0x14007CCC0, 5, RB_SkipPass_Hk); // Sun shadow map
    Utils::Hook::Detour(0x14007A5C0, 5, RB_SkipPass_Hk); // Spot shadow maps
    Utils::Hook::Detour(0x140079BB0, 5, RB_SkipPass_Hk); // Depth prepass
    Utils::Hook::Detour(0x14007A3B0, 5, RB_SkipPass_Hk); // Additive lights
    Utils::Hook::Detour(0x140063430, 5, RB_SkipPass_Hk); // Post effects

    Renderer::OnBackendFrame([](IDirect3DDevice9*)
    {
      if (RemixDevice) RemixDevice->EndFrame();
    });

    Command::Add("remix_stats", []
    {
      if (RemixDevice) RemixDevice->PrintStats();
    });
  }
}

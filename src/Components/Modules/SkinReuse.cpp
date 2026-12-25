#include "SkinReuse.hpp"
#include "ExtraFrames.hpp"

#include <emmintrin.h>

namespace Components
{
  Dvar::Var SkinReuse::CLExtraFramesReuseSkins;
  std::unique_ptr<SkinReuse::entry_t[]> SkinReuse::Entries;
  std::unique_ptr<char[]> SkinReuse::Memory;
  std::atomic<std::size_t> SkinReuse::Used = 0;
  std::atomic<int> SkinReuse::Active = 0;

  namespace
  {
    // Call the function with each bone that the surface uses.
    //
    template <typename F>
    void ForEachBone(const Game::XSurface* surface, F function)
    {
      for (std::size_t i = 0; i < ARRAYSIZE(surface->partBits); ++i)
      {
        for (auto bits = static_cast<std::uint32_t>(surface->partBits[i]); bits;)
        {
          const auto bit = std::countl_zero(bits);
          function(static_cast<int>(i) * 32 + bit);
          bits &= ~(0x80000000u >> bit);
        }
      }
    }
  }

  void SkinReuse::Clear()
  {
    // The game waits for its workers before it's done with a frame, so this is
    // only to be sure.
    //
    while (Active.load(std::memory_order_acquire))
    {
      YieldProcessor();
    }

    if (!Used.load(std::memory_order_relaxed))
    {
      return;
    }

    for (std::size_t i = 0; i < MAX_ENTRIES; ++i)
    {
      Entries[i].state.store(FREE, std::memory_order_relaxed);
    }

    Used.store(0, std::memory_order_release);
  }

  std::uint64_t SkinReuse::Hash(const Game::XSurface* surface, const char* bones)
  {
    auto hash = reinterpret_cast<std::uintptr_t>(surface) * 0x9E3779B97F4A7C15;

    // Where the bones are is enough to tell most of them apart. Find() compares
    // the rest.
    //
    ForEachBone(surface, [&](const int bone)
    {
      std::uint64_t position[2];
      std::memcpy(position, bones + bone * MATRIX_SIZE + 48, sizeof(position));

      hash = (std::rotl(hash, 5) ^ position[0]) * 0x9E3779B97F4A7C15;
      hash = (std::rotl(hash, 5) ^ position[1]) * 0x9E3779B97F4A7C15;
    });

    return hash ^ (hash >> 32);
  }

  char* SkinReuse::Allocate(const std::size_t size)
  {
    const auto offset = Used.fetch_add((size + 15) & ~static_cast<std::size_t>(15), std::memory_order_relaxed);

    return offset + size <= MAX_BYTES ? &Memory[offset] : nullptr;
  }

  const SkinReuse::entry_t* SkinReuse::Find(const Game::XSurface* surface, const std::uint64_t hash, const char* bones)
  {
    for (std::size_t i = 0; i < MAX_ENTRIES; ++i)
    {
      const auto& entry = Entries[(hash + i) % MAX_ENTRIES];

      if (entry.state.load(std::memory_order_acquire) != READY)
      {
        return nullptr;
      }

      if (entry.surface != surface || entry.hash != hash)
      {
        continue;
      }

      auto same = true;
      auto* kept = entry.bones;

      ForEachBone(surface, [&](const int bone)
      {
        same = same && !std::memcmp(kept, bones + bone * MATRIX_SIZE, MATRIX_SIZE);
        kept += MATRIX_SIZE;
      });

      if (same)
      {
        return &entry;
      }
    }

    return nullptr;
  }

  bool SkinReuse::Add(const Game::XSurface* surface, const std::uint64_t hash, const char* bones, const char* oldNormals, char* normals, char* vertices)
  {
    std::size_t boneCount = 0;
    ForEachBone(surface, [&](int) { ++boneCount; });

    auto* keptBones = Allocate(boneCount * MATRIX_SIZE);
    auto* keptVertices = Allocate(surface->vertCount * VERTEX_SIZE);

    if (!keptBones || !keptVertices)
    {
      return false;
    }

    // The game's own memory is meant to be written only, so have it write to
    // ours and copy from there.
    //
    Utils::Hook::Call<void(const Game::XSurface*, const char*, const char*, char*, char*)>(0x14006EFA0)(surface, bones, oldNormals, normals, keptVertices);
    Copy(surface, keptVertices, vertices);

    auto* to = keptBones;
    ForEachBone(surface, [&](const int bone)
    {
      std::memcpy(to, bones + bone * MATRIX_SIZE, MATRIX_SIZE);
      to += MATRIX_SIZE;
    });

    for (std::size_t i = 0; i < MAX_ENTRIES; ++i)
    {
      auto& entry = Entries[(hash + i) % MAX_ENTRIES];
      int state = FREE;

      if (entry.state.compare_exchange_strong(state, BUSY, std::memory_order_acquire))
      {
        entry.surface = surface;
        entry.hash = hash;
        entry.bones = keptBones;
        entry.vertices = keptVertices;
        entry.oldNormals = normals && oldNormals;
        entry.state.store(READY, std::memory_order_release);
        break;
      }
    }

    return true;
  }

  void SkinReuse::Copy(const Game::XSurface* surface, const char* from, char* to)
  {
    for (std::size_t i = 0; i < surface->vertCount * VERTEX_SIZE; i += sizeof(__m128i))
    {
      _mm_stream_si128(reinterpret_cast<__m128i*>(to + i), _mm_load_si128(reinterpret_cast<const __m128i*>(from + i)));
    }
  }

  void SkinReuse::R_SkinXSurface_Hk(const Game::XSurface* surface, const char* bones, const char* oldNormals, char* normals, char* vertices)
  {
    const auto skin = [&]
    {
      Utils::Hook::Call<void(const Game::XSurface*, const char*, const char*, char*, char*)>(0x14006EFA0)(surface, bones, oldNormals, normals, vertices);
    };

    if (!ExtraFrames::IsEnabled() || !CLExtraFramesReuseSkins.get<bool>())
    {
      skin();
      return;
    }

    Active.fetch_add(1, std::memory_order_acquire);

    // To save time the game takes the normals from its last frame, except for
    // once in a while (see r_fastSkin). If that is due, then only use what we
    // have if its normals are new as well. Otherwise they could stay old.
    //
    const auto hash = Hash(surface, bones);

    if (!ExtraFrames::IsDrawing())
    {
      if (!Add(surface, hash, bones, oldNormals, normals, vertices))
      {
        skin();
      }
    }
    else if (const auto* entry = Find(surface, hash, bones); entry && (oldNormals || !entry->oldNormals))
    {
      const auto* kept = entry->vertices;
      Copy(surface, kept, vertices);

      // The game takes the normals of its next frame from here.
      //
      if (normals)
      {
        for (std::size_t i = 0; i < surface->vertCount; ++i)
        {
          std::memcpy(normals + i * NORMAL_SIZE, kept + i * VERTEX_SIZE + NORMAL_OFFSET, NORMAL_SIZE);
        }
      }
    }
    else
    {
      skin();
    }

    Active.fetch_sub(1, std::memory_order_release);
  }

  SkinReuse::skinCache_t* SkinReuse::R_GetSkinCache_Hk(void* key)
  {
    auto* cache = Utils::Hook::Call<skinCache_t*(void*)>(0x1400D4210)(key);

    // The game counts how many frames in a row a surface has used the normals of
    // the frame before, and works them out again after three. That is slow, and
    // nothing has moved in an extra frame, so don't count those. The game adds
    // one after this.
    //
    if (ExtraFrames::IsDrawing() && CLExtraFramesReuseSkins.get<bool>() && cache->oldNormalsCount)
    {
      --cache->oldNormalsCount;
    }

    return cache;
  }

  SkinReuse::SkinReuse()
  {
    if (Dedicated::IsEnabled())
    {
      return;
    }

    static_assert(ARRAYSIZE(Game::XSurface::partBits) * 32 == MAX_BONES);

    Entries = std::make_unique<entry_t[]>(MAX_ENTRIES);
    Memory = std::make_unique_for_overwrite<char[]>(MAX_BYTES);

    CLExtraFramesReuseSkins = Dvar::Register<bool>("cl_extraFramesReuseSkins", true, Game::DVAR_ARCHIVE, "Don't work out the vertices of players and bodies again in extra frames");

    // The game writes the vertices past the cache, which makes reading them back
    // from our memory very slow. So use movaps rather than movntps. For its own
    // memory this makes no difference.
    //
    for (const std::uintptr_t address : {0x14006E1A3, 0x14006E905, 0x14006EE7A, 0x14006F085, 0x14006FE5F, 0x140070507, 0x1400708DD, 0x140070D17, 0x1400711A3, 0x140071839, 0x140071C27, 0x140072060, 0x1400722E0, 0x14007262E, 0x140072A7D})
    {
      Utils::Hook::Set<std::uint8_t>(address + 1, 0x29);
    }

    Utils::Hook(0x140065339, R_GetSkinCache_Hk, HOOK_CALL).install()->quick(); // R_PreSkinXSurface
    Utils::Hook(0x14006FA6C, R_SkinXSurface_Hk, HOOK_CALL).install()->quick(); // R_SkinXModelCmd
  }
}

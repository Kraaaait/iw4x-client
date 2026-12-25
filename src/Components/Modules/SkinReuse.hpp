#pragma once

namespace Components
{
  // Reuse the vertices of players, bodies and other animated models in extra
  // frames (see ExtraFrames).
  //
  // The game works out the vertices of these on the CPU for every frame that it
  // draws, but the models only move when the game runs. So we keep what each of
  // its frames came to, along with the bones that it came from. If an extra
  // frame asks for the same surface with exactly the same bones, then it gets a
  // copy. Anything else, such as another level of detail or the player's own
  // weapon while the view turns, is worked out as usual.
  //
  class SkinReuse : public Component
  {
  public:
    SkinReuse();

    // Forget everything. Only call this while no frame is being drawn.
    //
    static void Clear();

  private:
    static constexpr std::size_t VERTEX_SIZE = 32;

    // The offset and size of the normal and tangent in a vertex.
    //
    static constexpr std::size_t NORMAL_OFFSET = 24;
    static constexpr std::size_t NORMAL_SIZE = 8;

    // The bones that a surface can use, and the size of the matrix of each.
    //
    static constexpr int MAX_BONES = 192;
    static constexpr std::size_t MATRIX_SIZE = 64;

    static constexpr std::size_t MAX_ENTRIES = 4096;
    static constexpr std::size_t MAX_BYTES = 16 * 1024 * 1024;

    // The state goes from free to busy to ready. The worker threads fill these
    // in at the same time.
    //
    enum state_t { FREE, BUSY, READY };

    struct entry_t
    {
      std::atomic<int> state;
      const Game::XSurface* surface;
      std::uint64_t hash;
      const char* bones;
      const char* vertices;
      bool oldNormals;
    };

    // What the game remembers about the last time that it drew a surface.
    //
    struct skinCache_t
    {
      int frameCount;
      int offset;
      std::uint16_t vertCount;
      std::uint16_t oldNormalsCount;
    };

    static Dvar::Var CLExtraFramesReuseSkins;
    static std::unique_ptr<entry_t[]> Entries;
    static std::unique_ptr<char[]> Memory;
    static std::atomic<std::size_t> Used;
    static std::atomic<int> Active;

    static std::uint64_t Hash(const Game::XSurface* surface, const char* bones);
    static char* Allocate(std::size_t size);
    static const entry_t* Find(const Game::XSurface* surface, std::uint64_t hash, const char* bones);
    static bool Add(const Game::XSurface* surface, std::uint64_t hash, const char* bones, const char* oldNormals, char* normals, char* vertices);
    static void Copy(const Game::XSurface* surface, const char* from, char* to);

    static skinCache_t* R_GetSkinCache_Hk(void* key);
    static void R_SkinXSurface_Hk(const Game::XSurface* surface, const char* bones, const char* oldNormals, char* normals, char* vertices);
  };
}

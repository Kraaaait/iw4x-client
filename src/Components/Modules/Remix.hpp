#pragma once

namespace Components
{
  // Path tracing through NVIDIA RTX Remix, enabled with -remix.
  //
  // Remix replaces d3d9.dll and rebuilds the scene from the draw calls it
  // sees, but it only understands fixed-function ones: a world, a view and a
  // projection matrix, float vertices and a color texture. The game draws
  // everything with shaders and packed vertices. So we put a device in
  // between that redraws the 3D scene the way Remix wants it and leaves the
  // menus and the HUD alone.
  //
  class Remix : public Component
  {
  public:
    Remix();

    static bool IsEnabled();

    // Load the Remix runtime from the remix folder next to the executable.
    // Return null if it isn't there.
    //
    static IDirect3D9* CreateD3D9(UINT sdk);

  private:
    class Device;
    class Interface;

    typedef void(RB_DrawScene_t)(const Game::GfxViewInfo* viewInfo);

    static Device* RemixDevice;
    static RB_DrawScene_t* RB_DrawScene;

    static Dvar::Var RRemixLights;
    static Dvar::Var RRemixLightScale;

    static void RB_DrawScene_Hk(const Game::GfxViewInfo* viewInfo);
    static void RB_SkipPass_Hk();
  };
}

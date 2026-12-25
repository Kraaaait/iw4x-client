#pragma once

namespace Components
{
  // Draw more frames than the game runs.
  //
  // How far players jump and how fast they move depends on the rate that the
  // game runs at. It also counts time in whole milliseconds, so past 1000
  // frames per second it runs too fast. So we leave its frames to com_maxfps
  // and draw again while we wait for the next one, with the view turned by the
  // mouse movement that arrived in the meantime.
  //
  class ExtraFrames : public Component
  {
  public:
    ExtraFrames();

    static bool IsEnabled();

    // Return true if the game is in a state to draw an extra frame.
    //
    static bool CanDraw();

    // Draw an extra frame if one is due. Otherwise return false. The game's
    // next frame is due at the specified time (see Sys_Milliseconds()), and if
    // fit is true, then only draw if we are likely to be done by then.
    //
    static bool Draw(int nextGameFrame, bool fit);

    // Account for the frame that the game is about to run (and draw).
    //
    static void OnGameFrame();

  private:
    static Dvar::Var CLExtraFrames;
    static Dvar::Var CLExtraFramesMax;
    static bool Drawing;
    static std::int64_t NextFrame;
    static std::int64_t DrawTime;

    static std::int64_t Frequency();
    static std::int64_t Now();
    static bool Fits(int nextGameFrame);
    static void Advance();
    static void TurnView();

    static void CL_CreateCmdDuringDraw_Hk(int localClientNum);
    static void CL_CreateCmd_Hk(int localClientNum);
    static void CL_SendCmd_Hk(int localClientNum);
    static void CL_SetPredictedData_Hk(int localClientNum, const float* origin, const float* velocity, const float* viewangles, int bobCycle, int movementDir);
  };
}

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
    using predicate_t = int (*)();

    ExtraFrames();

    static bool IsEnabled();

    // Return true if the game is in a state to draw an extra frame.
    //
    static bool CanDraw();

    // Return true while we draw an extra frame.
    //
    static bool IsDrawing();

    // Draw an extra frame if one is due. Otherwise return false. The game's
    // next frame is due at the specified time (see Sys_Milliseconds()), and if
    // fit is true, then only draw if we are likely to be done by then.
    //
    static bool Draw(int nextGameFrame, bool fit);

    // Account for the frame that the game is about to run (and draw).
    //
    static void OnGameFrame();

    // Wait like 0x1400470D0 does, except that with extra frames we first poll
    // the predicate for a while. The game's wait sleeps for up to a
    // millisecond at a time, which is longer than such a frame takes.
    //
    static void Wait(predicate_t predicate);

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
    static void R_WaitFramesInFlight_Hk(int msec);
  };
}

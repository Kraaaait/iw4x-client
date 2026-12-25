#include "ExtraFrames.hpp"

namespace Components
{
  Dvar::Var ExtraFrames::CLExtraFrames;
  Dvar::Var ExtraFrames::CLExtraFramesMax;
  bool ExtraFrames::Drawing = false;
  std::int64_t ExtraFrames::NextFrame = 0;
  std::int64_t ExtraFrames::DrawTime = 0;

  std::int64_t ExtraFrames::Frequency()
  {
    static const auto frequency = []
    {
      LARGE_INTEGER i;
      QueryPerformanceFrequency(&i);
      return static_cast<std::int64_t>(i.QuadPart);
    }();

    return frequency;
  }

  std::int64_t ExtraFrames::Now()
  {
    LARGE_INTEGER i;
    QueryPerformanceCounter(&i);
    return i.QuadPart;
  }

  bool ExtraFrames::IsEnabled()
  {
    return CLExtraFrames.get<bool>();
  }

  bool ExtraFrames::CanDraw()
  {
    // Demos advance their time as they are drawn, so we stay out of them.
    //
    return Game::CL_GetLocalClientConnectionState(0) == Game::CA_ACTIVE && !Utils::Hook::Get<int>(0x140C397B4);
  }

  void ExtraFrames::Advance()
  {
    const auto f = CLExtraFramesMax.get<int>();
    const auto now = Now();

    // Keep to a fixed rhythm, so that the frames that the game draws take the
    // place of an extra one. If we are late we don't try to catch up, though.
    //
    NextFrame = f > 0 ? std::max(NextFrame + Frequency() / f, now) : now;
  }

  bool ExtraFrames::Fits(const int nextGameFrame)
  {
    // The game's clock only counts milliseconds, which is about as long as a
    // frame takes. So work out when its milliseconds begin on ours: that's the
    // earliest that we have ever seen one. We let go of that slowly in case the
    // clocks drift apart.
    //
    static auto begin = std::numeric_limits<std::int64_t>::max();

    const auto time = [](const int msec)
    {
      return static_cast<std::int64_t>(msec) * Frequency() / 1000;
    };

    const auto msec = Game::Sys_Milliseconds();
    const auto now = Now();
    const auto offset = now - time(msec);

    begin = offset < begin ? offset : begin + (offset - begin) / 65536;

    // Being a little late is fine, since ComFrameWait() makes up for it in the
    // next wait. Without this we would leave a good part of each wait unused.
    //
    return now + DrawTime <= begin + time(nextGameFrame) + Frequency() / 2000;
  }

  void ExtraFrames::OnGameFrame()
  {
    // Note that an error leaves the frame through longjmp(), in which case
    // Draw() never gets to clear this.
    //
    Drawing = false;

    Advance();
  }

  bool ExtraFrames::Draw(const int nextGameFrame, const bool fit)
  {
    Drawing = false;

    if (Now() < NextFrame || !CanDraw() || (fit && !Fits(nextGameFrame)))
    {
      return false;
    }

    Advance();

    const auto begin = Now();

    // Pick up the input so far. This is also what the game's own wait does.
    // The keys end up in the state that the next command is made from.
    //
    // Note that it also handles packets, which can end the match.
    //
    Game::Com_EventLoop();

    if (!CanDraw())
    {
      return false;
    }

    // Ragdolls move by the time of the game's last frame whenever we draw. They
    // have done so already, and the game sets this again before its next frame.
    //
    *reinterpret_cast<int*>(0x141E0A53C) = 0;

    Drawing = true;
    Game::SCR_UpdateScreen();
    Drawing = false;

    // Expect the next one to take about as long. Go up faster than down, since
    // being late costs the game a frame while being early only costs us one.
    // The limit makes sure that one long hitch can't stop us for good.
    //
    const auto time = std::min(Now() - begin, Frequency() / 500);
    DrawTime += (time - DrawTime) / (time > DrawTime ? 2 : 16);

    return true;
  }

  // The game makes its commands while it draws, right before it predicts the
  // player. An extra frame must not make any.
  //
  void ExtraFrames::CL_CreateCmdDuringDraw_Hk(const int localClientNum)
  {
    if (!Drawing)
    {
      Utils::Hook::Call<void(int)>(0x1400F6DA0)(localClientNum);
    }
  }

  void ExtraFrames::CL_CreateCmd_Hk(const int localClientNum)
  {
    if (!Drawing)
    {
      Utils::Hook::Call<void(int)>(0x1400F5DE0)(localClientNum);
    }
  }

  void ExtraFrames::CL_SendCmd_Hk(const int localClientNum)
  {
    if (!Drawing)
    {
      Utils::Hook::Call<void(int)>(0x1400F7570)(localClientNum);
    }
  }

  ExtraFrames::ExtraFrames()
  {
    if (Dedicated::IsEnabled())
    {
      return;
    }

    CLExtraFrames = Dvar::Register<bool>("cl_extraFrames", false, Game::DVAR_ARCHIVE, "Draw more frames than com_maxfps while waiting for the game's next one");
    CLExtraFramesMax = Dvar::Register<int>("cl_extraFramesMax", 0, 0, 8000, Game::DVAR_ARCHIVE, "Maximum frames per second to draw with cl_extraFrames, or 0 for no limit");

    Utils::Hook(0x1400B84A3, CL_CreateCmdDuringDraw_Hk, HOOK_CALL).install()->quick(); // CG_DrawActiveFrame
    Utils::Hook(0x1400B8928, CL_SendCmd_Hk, HOOK_CALL).install()->quick(); // CG_DrawActiveFrame
    Utils::Hook(0x140101CDB, CL_CreateCmd_Hk, HOOK_CALL).install()->quick(); // SCR_UpdateFrame
    Utils::Hook(0x140101CE2, CL_SendCmd_Hk, HOOK_CALL).install()->quick(); // SCR_UpdateFrame
  }
}

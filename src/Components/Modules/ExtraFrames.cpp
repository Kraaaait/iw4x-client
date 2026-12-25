#include "ExtraFrames.hpp"
#include "RawMouse.hpp"
#include "SkinReuse.hpp"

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

  bool ExtraFrames::IsDrawing()
  {
    return Drawing;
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
    SkinReuse::Clear();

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
    // The keys end up in the state that the next command is made from, and the
    // mouse movement stays in RawMouse until the game asks for it.
    //
    // Note that it also handles packets, which can end the match.
    //
    Game::Com_EventLoop();

    if (!CanDraw())
    {
      return false;
    }

    auto& cl = Game::clients[0];
    auto& cmd = cl.cmds[cl.cmdNumber & (ARRAYSIZE(cl.cmds) - 1)];

    int angles[3];
    std::memcpy(angles, cmd.angles, sizeof(angles));

    // Ragdolls move by the time of the game's last frame whenever we draw. They
    // have done so already, and the game sets this again before its next frame.
    //
    *reinterpret_cast<int*>(0x141E0A53C) = 0;

    Drawing = true;
    Game::SCR_UpdateScreen();
    Drawing = false;

    // The command may not have been sent yet, so put back what the game made.
    //
    std::memcpy(cmd.angles, angles, sizeof(angles));

    // Expect the next one to take about as long. Go up faster than down, since
    // being late costs the game a frame while being early only costs us one.
    // The limit makes sure that one long hitch can't stop us for good.
    //
    const auto time = std::min(Now() - begin, Frequency() / 500);
    DrawTime += (time - DrawTime) / (time > DrawTime ? 2 : 16);

    return true;
  }

  void ExtraFrames::TurnView()
  {
    int dx, dy;
    if (!RawMouse::GetPendingMove(dx, dy))
    {
      return;
    }

    auto& cl = Game::clients[0];

    // Leave the view alone when the game would: when a menu has the mouse, or
    // when the player is frozen or steers something else.
    //
    constexpr auto PMF_FROZEN = 0x800;
    constexpr auto PMF_REMOTE_CONTROLLING = 0x80000;

    const auto pmFlags = Utils::Hook::Get<int>(0x1406CCCD4);

    if (Game::clientUIActives[0].keyCatchers || (pmFlags & (PMF_FROZEN | PMF_REMOTE_CONTROLLING)))
    {
      return;
    }

    // The mouse moves the player rather than the view while +strafe is held,
    // and pitch takes either +mlook or cl_freelook.
    //
    const auto* cl_freelook = Utils::Hook::Get<Game::dvar_t*>(0x140D02EA8);
    const auto* m_pitch = Utils::Hook::Get<Game::dvar_t*>(0x140D02EC0);
    const auto* m_yaw = Utils::Hook::Get<Game::dvar_t*>(0x140D02EC8);

    const auto strafe = Utils::Hook::Get<bool>(0x1406CBEA0);
    const auto look = Utils::Hook::Get<bool>(0x1406CBF04) || cl_freelook->current.enabled;
    const auto msec = Utils::Hook::Get<unsigned int>(0x140D02F14);

    if (strafe || !msec)
    {
      return;
    }

    // Let the game scale the movement, and then take back that it did.
    //
    const int mouse[] {cl.mouseDx[0], cl.mouseDx[1], cl.mouseDy[0], cl.mouseDy[1], cl.mouseIndex};

    cl.mouseDx[cl.mouseIndex] += dx;
    cl.mouseDy[cl.mouseIndex] += dy;

    float x, y;
    Utils::Hook::Call<void(Game::clientActive_t*, float*, float*)>(0x1400F6C60)(&cl, &x, &y);

    cl.mouseDx[0] = mouse[0];
    cl.mouseDx[1] = mouse[1];
    cl.mouseDy[0] = mouse[2];
    cl.mouseDy[1] = mouse[3];
    cl.mouseIndex = mouse[4];

    // The rest is what CL_MouseMove() does, except for the aim assist. That
    // only applies to controllers and remembers what it did.
    //
    const auto limit = [msec](const float angle, const float maxSpeed)
    {
      const auto max = static_cast<float>(msec) * maxSpeed * 0.001f;
      return maxSpeed > 0.0f ? std::clamp(angle, -max, max) : angle;
    };

    const auto yaw = limit(x * m_yaw->current.value, cl.cgameMaxYawSpeed);
    const auto pitch = limit(y * m_pitch->current.value, cl.cgameMaxPitchSpeed);

    // Turn the newest command, which the prediction then takes the view from.
    //
    auto& angles = cl.cmds[cl.cmdNumber & (ARRAYSIZE(cl.cmds) - 1)].angles;

    const auto turn = [](int& angle, const float degrees)
    {
      angle = (angle + static_cast<int>(std::lround(degrees * (65536.0f / 360.0f)))) & 0xFFFF;
    };

    turn(angles[1], -yaw);

    if (look)
    {
      turn(angles[0], pitch);
    }
  }

  // The game makes its commands while it draws, right before it predicts the
  // player. An extra frame must not make any, but it's the last chance to look
  // at the mouse.
  //
  void ExtraFrames::CL_CreateCmdDuringDraw_Hk(const int localClientNum)
  {
    if (Drawing)
    {
      TurnView();
      return;
    }

    Utils::Hook::Call<void(int)>(0x1400F6DA0)(localClientNum);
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

  // What the prediction came to is also sent to the server, so don't let it
  // see the view of an extra frame.
  //
  void ExtraFrames::CL_SetPredictedData_Hk(const int localClientNum, const float* origin, const float* velocity, const float* viewangles, const int bobCycle, const int movementDir)
  {
    if (!Drawing)
    {
      Utils::Hook::Call<void(int, const float*, const float*, const float*, int, int)>(0x1400F54B0)(localClientNum, origin, velocity, viewangles, bobCycle, movementDir);
    }
  }

  // The game sleeps for a millisecond at a time until the GPU is at most two
  // frames behind.
  //
  void ExtraFrames::R_WaitFramesInFlight_Hk(const int msec)
  {
    if (IsEnabled())
    {
      YieldProcessor();
      return;
    }

    Game::Sys_Sleep(msec);
  }

  void ExtraFrames::Wait(predicate_t predicate)
  {
    if (IsEnabled())
    {
      const auto end = Now() + Frequency() / 500;

      while (Now() < end)
      {
        if (predicate())
        {
          return;
        }

        YieldProcessor();
      }
    }

    Utils::Hook::Call<void(predicate_t)>(0x1400470D0)(predicate);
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
    Utils::Hook(0x1400E23CF, CL_SetPredictedData_Hk, HOOK_CALL).install()->quick(); // CG_PredictPlayerState

    Utils::Hook(0x14001B6C9, R_WaitFramesInFlight_Hk, HOOK_CALL).install()->quick(); // R_EndFrame
    Utils::Hook(0x140033344, Wait, HOOK_CALL).install()->quick(); // r_gpuSync2

    // The profiler hooks this one as well, and calls Wait() itself.
    //
#ifndef TRACY_ENABLE
    Utils::Hook(0x1400503DB, Wait, HOOK_CALL).install()->quick(); // backend, before it presents
#endif
  }
}

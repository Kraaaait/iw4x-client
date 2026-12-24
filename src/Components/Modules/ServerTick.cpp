#include "EntityPosition.hpp"
#include "Events.hpp"
#include "GameFrame.hpp"
#include "LagCompensation.hpp"
#include "ServerTick.hpp"

namespace Components
{
  Dvar::Var ServerTick::SVTickRate;

  namespace
  {
    using Clock = std::chrono::steady_clock;

    constexpr auto StockTickMsec = 50;

    // Scripts and killcams count in steps of 50 ms, so that has to be a whole
    // number of ticks.
    //
    constexpr std::array TickRates {20, 40, 60, 100, 120};

    // How far behind the server catches up. More than that is a map load rather
    // than a hitch.
    //
    constexpr auto MaxCatchUp = std::chrono::milliseconds(250);

    int& sv_nextFrameTime = *reinterpret_cast<int*>(0x1464FBD8C);
    int& sv_frameRequested = *reinterpret_cast<int*>(0x14650B788);
    bool& sv_frameStarted = *reinterpret_cast<bool*>(0x1464FBD90);

    // How fast time passes. Com_Frame() works it out from the timescale dvars and
    // the slow motion.
    //
    const float& com_timescaleValue = *reinterpret_cast<float*>(0x140422F60);

    // We read the rate once: changing it while the server runs would throw the
    // server time off its ticks.
    //
    int Rate = 0;

    bool DeadlineSet = false;
    Clock::time_point Deadline;
  }

  int ServerTick::GetRate()
  {
    if (!Rate)
    {
      const auto wanted = SVTickRate.get<int>();

      for (const auto rate : TickRates)
      {
        if (rate <= wanted)
        {
          Rate = rate;
        }
      }

      if (Rate != wanted)
      {
        Logger::Warning(Game::CON_CHANNEL_SERVER, "sv_tickrate {} is not supported, using {}\n", wanted, Rate);
        SVTickRate.set(Rate);
      }
    }

    return Rate;
  }

  bool ServerTick::IsFast()
  {
    return Dedicated::IsEnabled() && GetRate() > TickRates.front();
  }

  bool ServerTick::IsArchived()
  {
    return *Game::svs_time % StockTickMsec == 0;
  }

  bool ServerTick::IsPaced()
  {
    return DeadlineSet && Dedicated::IsRunning();
  }

  std::chrono::steady_clock::time_point ServerTick::GetDeadline()
  {
    return Deadline;
  }

  // Ticks are at k * 1000 / rate, rounded down, so that they average exactly
  // 1000 / rate ms (8, 8 and 9 ms at 120 Hz) and that every multiple of 50 ms is
  // one.
  //
  int ServerTick::GetNextTick(int time)
  {
    const auto rate = static_cast<std::int64_t>(GetRate());

    auto tick = time * rate / 1000 + 1;
    while (tick * 1000 / rate <= time)
    {
      ++tick;
    }

    return static_cast<int>(tick * 1000 / rate);
  }

  int ServerTick::GetTickLength(int time)
  {
    return GetNextTick(time) - time;
  }

  // What SV_Frame() does after its wait. The game adds up msec here until it has
  // 50 of them. But that is an average of the last few frames, which would make
  // ticks of 8 ms run in pairs. So we ignore it and run one tick each time a
  // deadline on a precise clock passes.
  //
  void ServerTick::SV_Frame()
  {
    const auto now = Clock::now();

    if (!DeadlineSet)
    {
      Deadline = now;
      DeadlineSet = true;
    }

    if (now < Deadline)
    {
      return;
    }

    // Clients slow their time down in slow motion, so the ticks have to come
    // slower too.
    //
    const auto rate = static_cast<double>(GetRate()) * com_timescaleValue;
    const auto period = std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / rate));

    // After a hitch, the ticks that are due run back to back, so that the server
    // time doesn't fall behind the clients'.
    //
    Deadline += period;
    if (now - Deadline > MaxCatchUp)
    {
      Deadline = now + period;
    }

    // Stop the server time from overflowing.
    //
    if (Utils::Hook::Call<bool()>(0x14023A6E0)())
    {
      return;
    }

    sv_nextFrameTime += GetTickLength(sv_nextFrameTime);
    if (*Game::svs_time - sv_nextFrameTime > StockTickMsec)
    {
      sv_nextFrameTime += GetTickLength(sv_nextFrameTime);
    }

    sv_frameRequested = 1;

    // Wake the server thread. Threading replaces this call with the frame
    // itself.
    //
    const auto wake = 0x14023AB7C + *reinterpret_cast<std::int32_t*>(0x14023AB78);
    Utils::Hook::Call<void()>(wake)();

    sv_frameStarted = true;
    Utils::Hook::Call<void()>(0x140209040)();
  }

  void ServerTick::AdvanceTime()
  {
    if (!IsFast())
    {
      *Game::svs_time += StockTickMsec;
      return;
    }

    const auto length = GetTickLength(*Game::svs_time);
    *Game::svs_time += length;
    GameFrame::SetLength(length);
  }

  void ServerTick::RunFrame(int levelTime)
  {
    Utils::Hook::Call<void(int)>(0x14019EA50)(levelTime); // G_RunFrame

    if (IsFast())
    {
      EntityPosition::UpdatePlayers();
      LagCompensation::RecordTick();
    }
  }

  // While the server catches up after a hitch, clients have no use for a burst
  // of snapshots. The archived ones still go out, since this is also what
  // archives them.
  //
  void ServerTick::SV_SendClientMessages_Hk()
  {
    if (IsPaced() && !IsArchived() && Clock::now() >= Deadline)
    {
      return;
    }

    EntityPosition::ApplyMissiles();
    Utils::Hook::Call<void()>(0x140240040)();
    EntityPosition::RestoreMissiles();
  }

  ServerTick::ServerTick()
  {
    AssertOffset(Game::level_locals_t, time, 0x3C8);

    if (!Dedicated::IsEnabled())
    {
      return;
    }

    SVTickRate = Dvar::Register<int>("sv_tickrate", 20, 20, 120, Game::DVAR_NONE, "How many times a second the server advances its time and sends snapshots: 20, 40, 60, 100 or 120. Set it on the command line");

    // Leave the game as it is at 20 Hz. The first map loads after this, so its
    // scripts count their waits at the right rate.
    //
    Events::OnSVInit([]
    {
      if (!IsFast())
      {
        return;
      }

      GameFrame::SetRate(GetRate());

      Utils::Hook(0x14023AAEF, ServerTick_SVFrameStub, HOOK_JUMP).install()->quick();

      Utils::Hook(0x14023B5D9, SV_SendClientMessages_Hk, HOOK_JUMP).install()->quick();

      // SV_SendClientMessages() archives each frame it sends, and killcams look
      // frames up assuming that they are 50 ms apart. So only archive the ticks
      // that are.
      //
      Utils::Hook(0x1402407C5, ServerTick_ArchiveSnapshotStub, HOOK_JUMP).install()->quick();
      Utils::Hook(0x140240826, ServerTick_StoreArchiveStub, HOOK_JUMP).install()->quick();
      Utils::Hook::Nop(0x14024082B, 1);

      // For the same reason, clients that watch a killcam only get a snapshot
      // when there is a new frame to show.
      //
      Utils::Hook(0x1402401FB, ServerTick_KillcamSnapshotStub, HOOK_JUMP).install()->quick();
      Utils::Hook::Nop(0x140240200, 5);
    });
  }
}

void ServerTick_SVFrame()
{
  Components::ServerTick::SV_Frame();
}

bool ServerTick_IsArchived()
{
  return Components::ServerTick::IsArchived();
}

bool ServerTick_SkipKillcamSnapshot(int clientNum)
{
  // G_GetClientArchiveTime
  //
  return !Components::ServerTick::IsArchived() && Utils::Hook::Call<int(int)>(0x14019CEA0)(clientNum) > 0;
}

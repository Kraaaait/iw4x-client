#include "Events.hpp"
#include "LagCompensation.hpp"
#include "ServerTick.hpp"

namespace Components
{
  namespace
  {
    // The game rewinds 400 ms at most, which is 48 ticks at 120 Hz.
    //
    constexpr auto TickCount = 64u;

    struct Position
    {
      bool valid;
      float origin[3];
      float yaw;
    };

    struct Tick
    {
      int time;
      std::array<Position, Game::MAX_CLIENTS> clients;
    };

    std::array<Tick, TickCount> Ticks {};
    std::uint32_t Newest = 0;
    std::uint32_t Recorded = 0;

    const Tick& GetTick(std::uint32_t age)
    {
      return Ticks[(Newest - age) % TickCount];
    }
  }

  void LagCompensation::RecordTick()
  {
    const auto time = *Game::svs_time;

    // The server time starts over with the server.
    //
    if (Recorded && time <= GetTick(0).time)
    {
      Recorded = 0;
    }

    auto& tick = Ticks[++Newest % TickCount];
    tick.time = time;

    for (auto i = 0u; i < Game::MAX_CLIENTS; ++i)
    {
      auto* ent = &Game::g_entities[i];
      auto& client = tick.clients[i];

      client.valid = static_cast<int>(i) < Game::level->maxclients && ent->r.isInUse;
      if (client.valid)
      {
        Game::BG_EvaluateTrajectory(&ent->s.lerp.pos, time, client.origin);
        client.yaw = ent->s.lerp.apos.trBase[1];
      }
    }

    Recorded = std::min(Recorded + 1, TickCount);
  }

  bool LagCompensation::GetClientPositions_Hk(int time, float (*origins)[3], float (*angles)[3], bool* valid)
  {
    // The archive goes back further than we do.
    //
    if (!Recorded || time < GetTick(Recorded - 1).time)
    {
      return Utils::Hook::Call<bool(int, float(*)[3], float(*)[3], bool*)>(0x14023EDD0)(time, origins, angles, valid);
    }

    // Find the ticks on either side of the time.
    //
    auto age = 0u;
    while (age + 1 < Recorded && GetTick(age).time > time)
    {
      ++age;
    }

    const auto& before = GetTick(age);
    const auto& after = age ? GetTick(age - 1) : before;

    const auto length = after.time - before.time;
    const auto fraction = length ? static_cast<float>(time - before.time) / static_cast<float>(length) : 0.0f;

    auto any = false;
    for (auto i = 0u; i < Game::MAX_CLIENTS; ++i)
    {
      const auto& from = before.clients[i];
      const auto& to = after.clients[i].valid ? after.clients[i] : from;
      if (!from.valid)
      {
        continue;
      }

      for (auto j = 0; j < 3; ++j)
      {
        origins[i][j] = from.origin[j] + (to.origin[j] - from.origin[j]) * fraction;
      }

      angles[i][0] = 0.0f;
      angles[i][1] = from.yaw + std::remainder(to.yaw - from.yaw, 360.0f) * fraction;
      angles[i][2] = 0.0f;

      valid[i] = true;
      any = true;
    }

    return any;
  }

  LagCompensation::LagCompensation()
  {
    Events::OnSVInit([]
    {
      if (!ServerTick::IsFast())
      {
        return;
      }

      // G_AntiLagRewindClientPos(), and the melee code that x64 inlines it into.
      //
      Utils::Hook(0x140187F6A, GetClientPositions_Hk, HOOK_CALL).install()->quick();
      Utils::Hook(0x1401891EE, GetClientPositions_Hk, HOOK_CALL).install()->quick();
    });
  }
}

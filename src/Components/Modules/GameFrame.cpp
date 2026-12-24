#include "GameFrame.hpp"

namespace Components
{
  namespace
  {
    // What the game has in constants. We point the instructions that load them
    // here instead.
    //
    struct Values
    {
      float seconds;         // 0.05
      float perSecond;       // 20
      float fragmentSeconds; // 1 / 60, three times a frame
      float javelinAngle;    // 180
      float wheelStep;       // 5
      float msec;            // 50
      float scriptRate;      // 20
      float itemPerSecond;   // 20
    };

    struct Site
    {
      std::uintptr_t place;
      std::size_t length;
    };

    constexpr auto StockMsec = 50;

    constexpr std::uintptr_t Seconds = 0x1403E29CC;
    constexpr std::uintptr_t PerSecond = 0x1403E2CE8;

    // Loads of 0.05.
    //
    constexpr std::array SecondsSites
    {
      Site {0x14019ED96, 8}, // G_RunFrame, physics
      Site {0x1401E2FE6, 8}, // Vehicle physics

      // Missiles.
      //
      Site {0x14016F997, 8},
      Site {0x140172E70, 8},
      Site {0x1401738B6, 8},
      Site {0x140173CB2, 9},
      Site {0x140173D6C, 8},
      Site {0x140173D9A, 8},
      Site {0x140174F46, 8},
      Site {0x1401751D0, 8},
      Site {0x14017575D, 8},

      // Turrets.
      //
      Site {0x1401918D0, 8},
      Site {0x140192630, 9},

      // Vehicles and helicopters.
      //
      Site {0x14028D6E1, 9},
      Site {0x14028DCEF, 8},
      Site {0x14028F2A3, 8},
      Site {0x14028F59C, 9},
      Site {0x1402940DF, 9},
      Site {0x14029488E, 8},
      Site {0x140294D0C, 8},
      Site {0x140294DC7, 8},
      Site {0x140294E45, 8},
      Site {0x1402974B0, 9},
      Site {0x140298045, 8},
      Site {0x14029860E, 9},
      Site {0x140298BC5, 8},
      Site {0x140298CB3, 8},
      Site {0x140298E7B, 9},
      Site {0x140299325, 9},
      Site {0x140299780, 9},
      Site {0x14029CB23, 8},
      Site {0x14029D9A5, 8},
      Site {0x14029DA5E, 8},
    };

    // Loads of 20, where it turns a distance per frame into a speed.
    //
    constexpr std::array PerSecondSites
    {
      Site {0x140173810, 9}, // Missiles
      Site {0x140173890, 8},
      Site {0x14017563E, 8},

      Site {0x14028DDF3, 8}, // Vehicles and helicopters
      Site {0x140292BEB, 8},
      Site {0x1402944C4, 8},
      Site {0x1402945CB, 9},
      Site {0x140298279, 8},
    };

    // Turrets and vehicles that think every 50 ms, by the immediate that they add
    // to the level time.
    //
    constexpr std::array<std::uintptr_t, 5> ThinkSites
    {
      0x14018FCC7,
      0x140191551,
      0x140191B59,
      0x14029044B,
      0x140293437,
    };

    // The game sets latestSnapshotTime of level_bgs every frame, and works out
    // how fast to play a walk from the distance since. The positions are whole
    // units, so over a short frame that is mostly rounding.
    //
    int& bgs_latestSnapshotTime = *reinterpret_cast<int*>(0x14185EF4C);

    // Grenade settings that apply each time a grenade touches the ground.
    //
    struct ContactDvar
    {
      std::uintptr_t place; // Loads the pointer to the dvar
      std::uintptr_t dvar;
    };

    constexpr std::array ContactDvars
    {
      ContactDvar {0x140173138, 0x1417AC098}, // grenadeFrictionLow
      ContactDvar {0x14017312F, 0x1417AC0A0}, // grenadeFrictionHigh
      ContactDvar {0x14016F8C4, 0x1417AC0B0}, // grenadeBumpFreq
      ContactDvar {0x14016FBEF, 0x1417AC0E8}, // grenadeCurveMax
    };

    // Copies of the dvars, for the contact that the game is working on. The
    // game loads the pointers, so those have to be near it.
    //
    std::array<Game::dvar_t, ContactDvars.size()> Contact;
    const Game::dvar_t** ContactPointers = nullptr;

    Values* Frame = nullptr;
    int Rate = 0;

    // A grenade that rolls touches the ground every frame on a 20 Hz server, and
    // each time loses a part of its speed. On a faster server it touches the
    // ground more often, so make that part smaller. One that comes down from a
    // throw has been in the air for longer, and bounces as it always did.
    //
    bool BounceGrenade_Hk(const float* velocity, float dot, const float* normal, int surface, const Game::WeaponDef* weapon, Game::trajectory_t* pos, float* speed, float* direction)
    {
      const auto elapsed = std::clamp(Game::level->time - pos->trTime, 0, StockMsec);
      const auto scale = static_cast<float>(elapsed) / StockMsec;

      for (std::size_t i = 0; i < ContactDvars.size(); ++i)
      {
        const auto* dvar = *reinterpret_cast<const Game::dvar_t**>(ContactDvars[i].dvar);
        Contact[i].current.value = dvar->current.value * scale;
      }

      return Utils::Hook::Call<decltype(BounceGrenade_Hk)>(0x140173070)(velocity, dot, normal, surface, weapon, pos, speed, direction);
    }
  }

  void GameFrame::SetLength(int msec)
  {
    const auto time = *Game::svs_time;
    if (time < bgs_latestSnapshotTime || time - bgs_latestSnapshotTime >= StockMsec)
    {
      bgs_latestSnapshotTime = time;
    }

    const auto seconds = static_cast<float>(msec) * 0.001f;
    const auto scale = static_cast<float>(msec) / StockMsec;

    Frame->seconds = seconds;
    Frame->perSecond = 1.0f / seconds;
    Frame->fragmentSeconds = seconds / 3.0f;
    Frame->javelinAngle = 180.0f / scale;
    Frame->wheelStep = 5.0f * scale;
    Frame->msec = static_cast<float>(msec);
  }

  // At 20 Hz, a weapon that fires every 80 ms does so every other frame. Keep it
  // at that, or it would do more damage on a faster server.
  //
  int GameFrame::GetFireFrames(int fireTime)
  {
    const auto stockFrames = (fireTime + StockMsec - 1) / StockMsec;
    return stockFrames * StockMsec * Rate / 1000;
  }

  void GameFrame::SetRate(int rate)
  {
    assert(!Frame);

    Rate = rate;
    Frame = static_cast<Values*>(Utils::Hook::AllocateNear(0x14019EA50, sizeof(Values)));

    const auto load = [](const Site& site, std::uintptr_t from, const float& to)
    {
      Utils::Hook::Displace(site.place, site.length, from, reinterpret_cast<std::uintptr_t>(&to));
    };

    for (const auto& site : SecondsSites)
    {
      load(site, Seconds, Frame->seconds);
    }

    for (const auto& site : PerSecondSites)
    {
      load(site, PerSecond, Frame->perSecond);
    }

    load({0x14019EDD3, 8}, 0x1403874CC, Frame->fragmentSeconds);

    // The Javelin loses speed as it turns, by a part of it every frame.
    //
    load({0x140173DBD, 8}, 0x140363E7C, Frame->javelinAngle);

    // How far wheels steer in a frame.
    //
    load({0x1402932B9, 8}, 0x1403E2C94, Frame->wheelStep);
    load({0x1402932CA, 8}, 0x1403E2C94, Frame->wheelStep);

    // How many frames it takes helicopters to jitter from one side to another.
    //
    load({0x140297CC9, 8}, 0x140363E74, Frame->msec);

    ContactPointers = static_cast<const Game::dvar_t**>(Utils::Hook::AllocateNear(0x14016F650, sizeof(Game::dvar_t*) * ContactDvars.size()));

    for (std::size_t i = 0; i < ContactDvars.size(); ++i)
    {
      ContactPointers[i] = &Contact[i];
      Utils::Hook::Displace(ContactDvars[i].place, 7, ContactDvars[i].dvar, reinterpret_cast<std::uintptr_t>(&ContactPointers[i]));
    }

    Utils::Hook(0x14016F87C, BounceGrenade_Hk, HOOK_CALL).install()->quick();

    // Think again on the next frame, however long it is.
    //
    for (const auto place : ThinkSites)
    {
      Utils::Hook::Set<std::uint8_t>(place, 1);
    }

    // VM_Execute() turns the seconds of a script wait into frames: floats with a
    // constant, and integers with 'lea r14d, [rax + rax * 4]; shl r14d, 2'.
    //
    Frame->scriptRate = static_cast<float>(rate);
    load({0x140229F33, 9}, PerSecond, Frame->scriptRate);

    Utils::Hook::Set<std::uint32_t>(0x14022B78C, 0x00F06B44 | static_cast<std::uint32_t>(rate) << 24); // imul r14d, eax, rate
    Utils::Hook::Nop(0x14022B790, 4);

    // Turrets and vehicles take 50 ms a frame off the time until a player can fire
    // again. Take 1 off instead, and count that time in frames.
    //
    Utils::Hook::Set<std::int8_t>(0x140191F72, -1);
    Utils::Hook::Set<std::int8_t>(0x14028FA7E, -1);

    Utils::Hook(0x140191FB3, GameFrame_TurretFireStub, HOOK_JUMP).install()->quick();
    Utils::Hook::Nop(0x140191FB8, 4);

    Utils::Hook(0x14029FBAC, GameFrame_VehicleFireStub, HOOK_JUMP).install()->quick();
    Utils::Hook::Nop(0x14029FBB1, 3);

    // Items that land, and players linked to something that moves, look one frame
    // ahead.
    //
    const auto msec = static_cast<std::uint8_t>(1000 / rate);

    Utils::Hook::Set<std::uint8_t>(0x14016CE75, msec);
    Utils::Hook::Set<std::uint8_t>(0x14016CFCB, msec);
    Utils::Hook::Set<std::uint32_t>(0x14016D2B7, msec);
    Utils::Hook::Set<std::uint8_t>(0x14018A85F, msec);

    Frame->itemPerSecond = 1000.0f / msec;
    load({0x14016D27B, 8}, PerSecond, Frame->itemPerSecond);

    // G_RunFrame() shouldn't set this, since SetLength() does.
    //
    Utils::Hook::Nop(0x14019EAAA, 6);

    SetLength(msec);
  }
}

int GameFrame_GetTurretFireFrames(int fireTime)
{
  return Components::GameFrame::GetFireFrames(fireTime);
}

int GameFrame_GetVehicleFireFrames(int fireTime)
{
  // A vehicle fires on the frame after the one that takes the last bit of time
  // off, which is 50 ms later on a 20 Hz server.
  //
  return Components::GameFrame::GetFireFrames(fireTime + 50) - 1;
}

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

    // The bones of a player, relative to their origin and yaw.
    //
    struct Pose
    {
      int numBones;
      alignas(16) std::array<Game::DObjAnimMat, 192> bones;
    };

    std::array<Tick, TickCount> Ticks {};
    std::uint32_t Newest = 0;
    std::uint32_t Recorded = 0;

    const Tick& GetTick(std::uint32_t age)
    {
      return Ticks[(Newest - age) % TickCount];
    }

    std::array<std::array<Pose, Game::MAX_CLIENTS>, TickCount> Poses {};

    // Whoever rewound the poses. A bullet that a riot shield deflects is fired
    // while the one that hit it is still being traced.
    //
    void* PoseOwner = nullptr;
    std::array<Game::DObj*, Game::MAX_CLIENTS> Posed {};
    std::uint32_t PosedTick = 0;

    int& sv_skelTimeStamp = *reinterpret_cast<int*>(0x14650AFAC);

    // Only players who are alive have bones that bullets can hit.
    //
    Game::DObj* GetPlayerDObj(const Game::gentity_s* ent)
    {
      if (!ent->r.isInUse || !(ent->r.svFlags & 2))
      {
        return nullptr;
      }

      return Utils::Hook::Call<Game::DObj*(const Game::gentity_s*)>(0x1401FB9D0)(ent); // Com_GetServerDObj
    }

    void RecordPose(Game::gentity_s* ent, Pose& pose)
    {
      pose.numBones = 0;

      auto* obj = GetPlayerDObj(ent);
      if (!obj)
      {
        return;
      }

      int partBits[6];
      std::ranges::fill(partBits, -1);
      Utils::Hook::Call<void(Game::gentity_s*, int*)>(0x1401AA370)(ent, partBits); // G_DObjCalcPose

      const auto numBones = static_cast<unsigned char>(obj->numBones);
      if (obj->skel.mat && numBones <= pose.bones.size())
      {
        std::copy_n(obj->skel.mat, numBones, pose.bones.begin());
        pose.numBones = numBones;
      }
    }

    // The game computes the bones of an object once per frame, when something
    // asks for them. So give it ours as the ones it has computed.
    //
    void ApplyPoses(int time)
    {
      auto age = 0u;
      while (age + 1 < Recorded && std::abs(GetTick(age + 1).time - time) <= std::abs(GetTick(age).time - time))
      {
        ++age;
      }

      PosedTick = (Newest - age) % TickCount;

      for (auto i = 0; i < Game::level->maxclients; ++i)
      {
        auto& pose = Poses[PosedTick][i];
        auto* obj = GetPlayerDObj(&Game::g_entities[i]);

        // The bones change with the weapon that they hold.
        //
        if (!obj || !pose.numBones || pose.numBones != static_cast<unsigned char>(obj->numBones))
        {
          continue;
        }

        obj->skel.mat = pose.bones.data();
        obj->skel.timeStamp = sv_skelTimeStamp;
        std::ranges::fill(obj->skel.partBits.skel, -1);
        Posed[i] = obj;
      }
    }

    // Make the game compute them again. The object may be gone, or be someone
    // else's, if the bullet killed the player.
    //
    void RemovePoses()
    {
      for (auto i = 0u; i < Posed.size(); ++i)
      {
        auto* obj = std::exchange(Posed[i], nullptr);
        if (obj && obj->skel.mat == Poses[PosedTick][i].bones.data())
        {
          obj->skel.mat = nullptr;
          obj->skel.timeStamp = 0;
        }
      }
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

      RecordPose(ent, Poses[Newest % TickCount][i]);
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

  void LagCompensation::G_AntiLagRewindClientPos_Hk(int time, void* save)
  {
    Utils::Hook::Call<void(int, void*)>(0x140187F10)(time, save);

    if (!PoseOwner && Recorded && time >= GetTick(Recorded - 1).time)
    {
      PoseOwner = save;
      ApplyPoses(time);
    }
  }

  void LagCompensation::G_AntiLag_RestoreClientPos_Hk(void* save)
  {
    if (PoseOwner == save)
    {
      PoseOwner = nullptr;
      RemovePoses();
    }

    Utils::Hook::Call<void(void*)>(0x140188170)(save);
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

      // Bullet_Fire() and thrown knives.
      //
      Utils::Hook(0x140161B59, G_AntiLagRewindClientPos_Hk, HOOK_CALL).install()->quick();
      Utils::Hook(0x140161D48, G_AntiLag_RestoreClientPos_Hk, HOOK_CALL).install()->quick();
      Utils::Hook(0x14017224F, G_AntiLagRewindClientPos_Hk, HOOK_CALL).install()->quick();
      Utils::Hook(0x140172261, G_AntiLag_RestoreClientPos_Hk, HOOK_CALL).install()->quick();
    });
  }
}

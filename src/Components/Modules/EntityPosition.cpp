#include "EntityPosition.hpp"

namespace Components
{
  namespace
  {
    // Send the rest of a player's position in hundredths of a unit.
    //
    constexpr auto PlayerMsec = 10;
    constexpr auto PlayerPrecision = 1000.0f / PlayerMsec;

    // Send missiles from where they were 10 ms ago, so that one unit per second
    // of velocity is a hundredth of a unit.
    //
    constexpr auto MissileMsec = 10;
    constexpr auto MissileSeconds = MissileMsec / 1000.0f;

    // What BG_EvaluateTrajectory() takes off the height for gravity.
    //
    constexpr auto MissileDrop = 400.0f * MissileSeconds * MissileSeconds;

    struct SavedTrajectory
    {
      Game::gentity_s* ent;
      Game::trajectory_t pos;
    };

    std::vector<SavedTrajectory> SavedMissiles;
  }

  // The game sends the velocity of players along with trBase (see
  // g_smoothClients), and clients work out where the player is at the time of the
  // snapshot. So work that out here, from the exact position. Send it as a
  // trajectory that has stopped long ago, with what doesn't fit in trBase as the
  // distance that it went.
  //
  void EntityPosition::UpdatePlayers()
  {
    for (auto i = 0; i < Game::level->maxclients; ++i)
    {
      auto* ent = &Game::g_entities[i];
      if (!ent->r.isInUse || !ent->client || ent->s.eType != Game::ET_PLAYER)
      {
        continue;
      }

      const auto& ps = ent->client->ps;
      auto& pos = ent->s.lerp.pos;
      auto& apos = ent->s.lerp.apos;

      if (pos.trType == Game::TR_INTERPOLATE || pos.trType == Game::TR_LINEAR_STOP)
      {
        float origin[3];
        Game::BG_EvaluateTrajectory(&pos, *Game::svs_time, origin);

        for (auto j = 0; j < 3; ++j)
        {
          if (std::trunc(ps.origin[j]) == pos.trBase[j])
          {
            origin[j] += ps.origin[j] - pos.trBase[j];
          }

          pos.trBase[j] = std::trunc(origin[j]);
          pos.trDelta[j] = std::round((origin[j] - pos.trBase[j]) * PlayerPrecision);
        }

        pos.trType = Game::TR_LINEAR_STOP;
        pos.trTime = 0;
        pos.trDuration = PlayerMsec;
      }

      // The network format has room for exact angles.
      //
      if (apos.trType == Game::TR_INTERPOLATE)
      {
        for (auto j = 0; j < 3; ++j)
        {
          if (std::trunc(ps.viewangles[j]) == apos.trBase[j])
          {
            apos.trBase[j] = ps.viewangles[j];
          }
        }
      }
    }
  }

  // Clients interpolate between the whole units of a TR_INTERPOLATE missile. Send
  // it as one that falls instead, and pick a velocity that is close to the real
  // one, but that takes the missile from a whole unit to its exact position.
  //
  // It has to stay close since clients shake the camera by it. And it has to be
  // TR_LOW_GRAVITY, as the killcam treats TR_GRAVITY missiles as grenades.
  //
  void EntityPosition::ApplyMissiles()
  {
    for (auto i = Game::level->maxclients; i < Game::level->num_entities; ++i)
    {
      auto* ent = &Game::g_entities[i];
      if (!ent->r.isInUse || ent->s.eType != Game::ET_MISSILE)
      {
        continue;
      }

      auto& pos = ent->s.lerp.pos;
      if (pos.trType != Game::TR_INTERPOLATE)
      {
        continue;
      }

      SavedMissiles.emplace_back(ent, pos);

      for (auto j = 0; j < 3; ++j)
      {
        const auto origin = pos.trBase[j] + (j == 2 ? MissileDrop : 0.0f);

        pos.trBase[j] = std::round(origin - pos.trDelta[j] * MissileSeconds);
        pos.trDelta[j] = std::round((origin - pos.trBase[j]) / MissileSeconds);
      }

      pos.trType = Game::TR_LOW_GRAVITY;
      pos.trTime = *Game::svs_time - MissileMsec;
      pos.trDuration = 0;
    }
  }

  void EntityPosition::RestoreMissiles()
  {
    for (const auto& saved : SavedMissiles)
    {
      saved.ent->s.lerp.pos = saved.pos;
    }

    SavedMissiles.clear();
  }
}

#pragma once

namespace Components
{
  // Lag compensation at the tick rate (see ServerTick).
  //
  // When a player fires, the server moves everyone else back to where the
  // shooter saw them. The game takes those positions from its killcam archive,
  // which has a frame every 50 ms, and interpolates. But clients that get a
  // snapshot every tick draw players along the path they really took, so we
  // record the positions of every tick and use those instead.
  //
  // The game leaves players in the pose they have now, so someone who crouched
  // since is still harder to hit. We record the bones of every tick too, and
  // bullets and thrown knives hit those.
  //
  class LagCompensation : public Component
  {
  public:
    LagCompensation();

    static void RecordTick();

  private:
    static bool GetClientPositions_Hk(int time, float (*origins)[3], float (*angles)[3], bool* valid);

    static void G_AntiLagRewindClientPos_Hk(int time, void* save);
    static void G_AntiLag_RestoreClientPos_Hk(void* save);
  };
}

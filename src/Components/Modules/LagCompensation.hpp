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
  class LagCompensation : public Component
  {
  public:
    LagCompensation();

    static void RecordTick();

  private:
    static bool GetClientPositions_Hk(int time, float (*origins)[3], float (*angles)[3], bool* valid);
  };
}

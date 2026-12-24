#pragma once

extern "C"
{
  void ClientClock_AdjustTimeDeltaStub();

  bool ClientClock_AdjustTimeDelta(int newDelta, int interval);
}

namespace Components
{
  // The client's clock on servers that send a snapshot more often than every 50
  // ms (see ServerTick).
  //
  // The game renders one snapshot interval plus 16 ms behind the newest snapshot.
  // On each snapshot it moves its clock 1 ms towards that, or 2 ms back if it
  // came within 8 ms of the newest one. At 120 snapshots a second, that moves
  // the clock by up to 240 ms a second, so everything stutters.
  //
  // Here, the clock follows the average arrival time of snapshots, as far behind
  // as they vary, and moves in small steps.
  //
  class ClientClock : public Component
  {
  public:
    ClientClock();

    static bool AdjustTimeDelta(int newDelta, int interval);
  };
}

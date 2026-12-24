#pragma once

extern "C"
{
  void GameFrame_TurretFireStub();
  void GameFrame_VehicleFireStub();

  int GameFrame_GetTurretFireFrames(int fireTime);
  int GameFrame_GetVehicleFireFrames(int fireTime);
}

namespace Components
{
  // Game frames shorter than 50 ms.
  //
  // The game passes the length of its frame around for some things, such as
  // animations. But physics, script waits, missiles, turrets and vehicles have it
  // compiled in as 50 ms, so they would speed up with the frame rate. This makes
  // them use the length of the frame that runs.
  //
  class GameFrame
  {
  public:
    // Prepare the game for the given number of frames a second. Call this once,
    // before a map loads.
    //
    static void SetRate(int rate);

    // Set how long the frame is that is about to run, once the server time is at it.
    //
    static void SetLength(int msec);

    // How many frames there are between two shots of a turret that a player uses.
    //
    static int GetFireFrames(int fireTime);
  };
}

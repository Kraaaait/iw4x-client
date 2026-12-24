#pragma once

extern "C"
{
  void ServerTick_SVFrameStub();
  void ServerTick_ArchiveSnapshotStub();
  void ServerTick_StoreArchiveStub();
  void ServerTick_KillcamSnapshotStub();

  void ServerTick_SVFrame();
  bool ServerTick_IsArchived();
  bool ServerTick_SkipKillcamSnapshot(int clientNum);
}

namespace Components
{
  // Higher server tick rates.
  //
  // The game runs its server at a fixed 20 Hz: every 50 ms it advances the
  // server time, runs a game frame and sends snapshots.
  //
  // With sv_tickrate above 20, a dedicated server does all of that at the given
  // rate instead. GameFrame makes the game itself run at the same speed.
  //
  class ServerTick : public Component
  {
  public:
    ServerTick();

    static Dvar::Var SVTickRate;

    static int GetRate();

    // Whether the server runs faster than the game's 20 Hz.
    //
    static bool IsFast();

    // Whether the snapshots of the current tick are archived for killcams, which
    // still happens every 50 ms.
    //
    static bool IsArchived();

    // Whether ticks run at a deadline, and when the next one is due.
    //
    static bool IsPaced();
    static std::chrono::steady_clock::time_point GetDeadline();

    static void SV_Frame();

    static void AdvanceTime();
    static void RunFrame(int levelTime);

  private:
    static int GetNextTick(int time);
    static int GetTickLength(int time);

    static void SV_SendClientMessages_Hk();
  };
}

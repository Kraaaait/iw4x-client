#pragma once

extern "C"
{
  void Snapshots_SetClientRateStub();

  void Snapshots_SetClientRate(Game::client_s* client);
}

namespace Components
{
  // Sending snapshots at the tick rate (see ServerTick).
  //
  // The game's limits on snapshots assume that a client gets 10 to 20 of them a
  // second, so they get in the way when it should get one every tick.
  //
  class Snapshots : public Component
  {
  public:
    Snapshots();

    static void SetClientRate(Game::client_s* client);

  private:
    static int GetSpacing(int lag);

    static void SV_SendMessageToClient_Hk(Game::msg_t* msg, Game::client_s* client);
    static int GetBandwidth_Hk(int maxClients);
  };
}

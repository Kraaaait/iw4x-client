#include "Events.hpp"
#include "ServerTick.hpp"
#include "Snapshots.hpp"

namespace Components
{
  namespace
  {
    // The least and the most bytes a second that we send a client. The game saves
    // rate in the player's config, so many ask for its default of 25000, which is
    // too little for a snapshot every tick.
    //
    constexpr auto MinRate = 100000;
    constexpr auto MaxRate = 250000;

    // The game keeps the last 32 snapshots of a client to build the next one
    // from. We keep the acknowledged one among the last 28.
    //
    constexpr auto SnapshotBackup = 32;
    constexpr auto SnapshotTarget = 28;

    // How long the game takes to back off from a client that doesn't answer, at
    // the 10 snapshots a second it was made for.
    //
    constexpr auto BackoffMsec = SnapshotBackup * 100;

    // When we sent each client its last messages, by message number, and how
    // many ticks apart its snapshots are now.
    //
    constexpr auto SentCount = 128;
    std::array<std::array<int, SentCount>, Game::MAX_CLIENTS> SentTimes {};
    std::array<int, Game::MAX_CLIENTS> Spacing {};
  }

  // Every client gets a snapshot each tick, whatever its snaps. The game saves
  // that in the player's config too, and limits it to 30.
  //
  void Snapshots::SetClientRate(Game::client_s* client)
  {
    client->rate = std::max(client->rate, MinRate);
    client->snapshotMsec = 1000 / ServerTick::GetRate();
  }

  // How many ticks apart snapshots have to be for SnapshotTarget of them to
  // cover the given time. That is 50 ms at most, as at 20 Hz.
  //
  int Snapshots::GetSpacing(int lag)
  {
    const auto rate = ServerTick::GetRate();
    return std::clamp(lag * rate / (SnapshotTarget * 1000) + 1, 1, rate / 20);
  }

  // The game builds a snapshot from the last one that the client acknowledged,
  // if that is one of the last 32. Otherwise it sends a whole one, and doubles
  // the time to the next each time, for a client that has stopped answering.
  //
  // At 120 Hz, 32 snapshots are only 267 ms. That is less than the ping of some
  // players, and less than a short connection problem. So space the snapshots
  // out as the acknowledged one gets older, and only let the game back off once
  // nothing has arrived for as long as it was made for.
  //
  void Snapshots::SV_SendMessageToClient_Hk(Game::msg_t* msg, Game::client_s* client)
  {
    const auto time = *Game::svs_time;
    const auto clientNum = client - Game::svs_clients;
    const auto message = client->header.netchan.outgoingSequence;
    const auto acknowledged = client->header.deltaMessage;

    SentTimes[clientNum][message % SentCount] = time;

    Utils::Hook::Call<void(Game::msg_t*, Game::client_s*)>(0x140240970)(msg, client);

    auto& spacing = Spacing[clientNum];
    if (client->header.state != Game::CS_ACTIVE || acknowledged < 0)
    {
      spacing = 1;
      return;
    }

    const auto behind = message - acknowledged;
    const auto lag = behind < SentCount ? time - SentTimes[clientNum][acknowledged % SentCount] : BackoffMsec;

    // Leave some room before going back to more snapshots, or a ping near the
    // edge keeps switching between the two.
    //
    spacing = std::max(GetSpacing(lag), std::min(spacing, GetSpacing(lag + 25)));

    if (behind >= SnapshotBackup && time - client->lastPacketTime < BackoffMsec)
    {
      client->nextSnapshotTime = std::min(client->nextSnapshotTime, time + 100);
    }

    client->nextSnapshotTime = std::max(client->nextSnapshotTime, time + spacing * 1000 / ServerTick::GetRate());
  }

  // The server only sends so many bytes every 100 ms, to all clients together,
  // which is meant for 10 snapshots a second.
  //
  int Snapshots::GetBandwidth_Hk(int maxClients)
  {
    return Game::Live_NecessaryBandwidth(maxClients) * (ServerTick::GetRate() / 10);
  }

  Snapshots::Snapshots()
  {
    AssertOffset(Game::client_s, lastPacketTime, 0x212D4);
    AssertOffset(Game::client_s, nextSnapshotTime, 0x212DC);
    AssertOffset(Game::client_s, rate, 0x212E8);
    AssertOffset(Game::client_s, snapshotMsec, 0x212EC);

    Events::OnSVInit([]
    {
      if (!ServerTick::IsFast())
      {
        return;
      }

      // SV_UserinfoChanged() limits the rate that the client asks for.
      //
      Utils::Hook::Set<std::uint32_t>(0x140237E7D, MaxRate);
      Utils::Hook::Set<std::uint32_t>(0x140237E89, MaxRate);

      // It then stores an interval that Dedicated skips, so we have room for a
      // call here.
      //
      Utils::Hook(0x140237EFD, Snapshots_SetClientRateStub, HOOK_CALL).install()->quick();

      // The next snapshot also waits for as long as the last one takes to send at
      // the client's rate, but at 25000 at most. On x86 that is sv_maxRate, which
      // x64 compiles in. At that rate anything over 176 bytes takes longer than a
      // tick at 120 Hz.
      //
      Utils::Hook::Set<std::uint32_t>(0x140240144, MaxRate); // SV_SendClientMessages
      Utils::Hook::Set<std::uint32_t>(0x140240222, MaxRate);
      Utils::Hook::Set<std::uint32_t>(0x140240B16, MaxRate); // SV_SendMessageToClient

      Utils::Hook(0x140240672, SV_SendMessageToClient_Hk, HOOK_CALL).install()->quick();
      Utils::Hook(0x1402400F9, GetBandwidth_Hk, HOOK_CALL).install()->quick();
    });
  }
}

void Snapshots_SetClientRate(Game::client_s* client)
{
  Components::Snapshots::SetClientRate(client);
}

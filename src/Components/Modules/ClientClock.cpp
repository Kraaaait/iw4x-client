#include "ClientClock.hpp"

namespace Components
{
  namespace
  {
    // Snapshots at least this far apart are the game's to handle.
    //
    constexpr auto SlowInterval = 50;

    // A difference that isn't jitter: the client just connected, or either side
    // stopped for a while.
    //
    constexpr auto MaxDifference = 100;

    constexpr auto MinMargin = 4.0f;

    // When snapshots arrive on average, as a difference between the server time
    // and ours, and how far they are from it on average.
    //
    float ArrivalMean = 0.0f;
    float ArrivalJitter = 0.0f;

    int LastStep = 0;
  }

  // newDelta is the time of the snapshot that just arrived minus our own time.
  // Returns false to let the game adjust the clock.
  //
  bool ClientClock::AdjustTimeDelta(int newDelta, int interval)
  {
    auto& client = Game::clients[0];

    const auto difference = static_cast<float>(newDelta) - ArrivalMean;
    if (interval >= SlowInterval || std::abs(difference) > MaxDifference)
    {
      ArrivalMean = static_cast<float>(newDelta);
      ArrivalJitter = 0.0f;
      return false;
    }

    ArrivalMean += difference / 32.0f;
    ArrivalJitter += (std::abs(difference) - ArrivalJitter) / 32.0f;

    const auto margin = std::max(ArrivalJitter * 3.0f, MinMargin);
    const auto target = ArrivalMean - static_cast<float>(interval) - margin;

    const auto gap = target - static_cast<float>(client.serverTimeDelta);
    if (std::abs(gap) > MaxDifference)
    {
      return false;
    }

    // Move 1 ms at a time, and not at all when we are close enough. Any more is
    // visible as stutter.
    //
    const auto wait = std::abs(gap) > 4.0f ? 10 : 50;
    const auto elapsed = Game::cls->realtime - LastStep;
    if (std::abs(gap) >= 1.5f && (elapsed < 0 || elapsed >= wait))
    {
      client.serverTimeDelta += gap > 0.0f ? 1 : -1;
      LastStep = Game::cls->realtime;
    }

    return true;
  }

  ClientClock::ClientClock()
  {
    AssertOffset(Game::clientStatic_t, realtime, 0x11C);

    if (Dedicated::IsEnabled())
    {
      return;
    }

    // CL_AdjustTimeDelta(), which x64 inlines into CL_SetCGameTime().
    //
    Utils::Hook(0x1400F51B7, ClientClock_AdjustTimeDeltaStub, HOOK_JUMP).install()->quick();
    Utils::Hook::Nop(0x1400F51BC, 7);
  }
}

bool ClientClock_AdjustTimeDelta(int newDelta, int interval)
{
  return Components::ClientClock::AdjustTimeDelta(newDelta, interval);
}

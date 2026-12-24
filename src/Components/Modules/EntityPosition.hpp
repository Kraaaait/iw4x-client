#pragma once

namespace Components
{
  // The exact positions of players in snapshots.
  //
  // The game sends them in whole units. A player who walks moves less than two
  // units a tick at 120 Hz, so others see them move by one, then two, then one
  // unit, which looks like jitter.
  //
  // Clients work out where a moving entity is at the time of each snapshot before
  // they interpolate. So we send the rest of the position as movement, which
  // every client understands.
  //
  class EntityPosition
  {
  public:
    // Put back what the game left out of the players' entity states, once a game
    // frame has updated them.
    //
    static void UpdatePlayers();
  };
}

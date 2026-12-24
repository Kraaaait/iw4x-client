#pragma once

namespace Components
{
  // The exact positions of players and guided missiles in snapshots.
  //
  // The game sends both in whole units. A player who walks moves less than two
  // units a tick at 120 Hz, so others see them move by one, then two, then one
  // unit, which looks like jitter. And the camera of a Predator missile sits on
  // the missile and is zoomed in, so there the rounding shakes the whole screen.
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

    // Guided missiles keep their position and velocity in the entity state that
    // the game sends. So these go around the code that sends it.
    //
    static void ApplyMissiles();
    static void RestoreMissiles();
  };
}

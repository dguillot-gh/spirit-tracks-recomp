// Gamepad controls on the train (Europe, revision 0): the game's own are on the touch screen only. B / Y (the DS's
// buttons, as the pad editor maps them) move the gear lever a notch up / down, A or the left stick's click pulls the
// whistle cord, and the right stick turns the view. The Train controls setting chooses them ("Gamepad") or Button
// actions' pointer on the train ("Pointer", st_actions.hpp). The frontend reads the player's buttons (Button actions
// take the face buttons from the game) and queues the lever's notches (gear) for the hook.
//
// The lever is the touch screen's train controls object (found in the heap by its first word, a pointer to the
// lever's state, 0x02138F00..0x02138FFF; the notch at + 0x1FC: 3 full speed, 2 slow, 1 neutral, 0 reverse), and
// writing the notch is all the game needs: the lever is drawn there, its state follows and the train goes. The
// whistle and the view have no such state: the game reads them from the stylus (the cord pulled down; a touch on the
// picture turns Link and the camera towards it), so they are touches here (main.cpp, train_touch).
#pragma once

#include <atomic>

namespace st::train {

inline std::atomic<bool> active{false};       // the train controls are on (set by the game thread's hook)
inline std::atomic<bool> gamepad{true};       // the Train controls setting is "Gamepad" (set by the frontend)
inline std::atomic<int> gear{0};              // notches to move the lever, + up / - down (frontend -> the hook)
inline std::atomic<bool> whistle{false};      // A was pressed on the train: pull the cord (train_touch)
inline std::atomic<bool> ls_held{false};      // the gamepad's left stick click (main thread)
inline std::atomic<int> look_x{0}, look_y{0};  // the gamepad's right stick, -1000..1000 (y down; main thread)

}  // namespace st::train

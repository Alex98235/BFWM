#ifndef BFWM_WINDOW_MANAGER_H
#define BFWM_WINDOW_MANAGER_H

#include <windows.h>

// Forward declarations
struct SharedState;
struct MainContext;

/**
 * @brief Owns window convergence and main-loop sleep management.
 *
 * Replaces ConvergeAsyncMoves, the MOVE_CHECK_INTERVAL_MS deadline, and
 * the Sleep(1) idle burn.  Tick() checks every tracked window's position
 * state (via Window::MoveInFlight / HasLastIssued) and returns TRUE when
 * any window is still busy — the main loop can then sleep in WaitMessage
 * instead of polling.
 */
class WindowManager {
 public:
   /**
    * @brief Run one convergence tick.
    *
    * Checks every window whose move is still in flight and re-runs the
    * focused workspace layout so the next desired rect is issued as soon
    * as the in-flight move lands.  Returns TRUE if any window is busy,
    * FALSE if everything is settled.
    */
   auto Tick(struct SharedState *shared, struct MainContext *main) -> BOOL;
};

#endif /* BFWM_WINDOW_MANAGER_H */
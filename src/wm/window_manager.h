#ifndef BFWM_WINDOW_MANAGER_H
#define BFWM_WINDOW_MANAGER_H

#include <cstddef>
#include <windows.h>

// Forward declarations
struct SharedState;
struct MainContext;
class Window;

// ── Per-window move entry (internal to WindowManager) ──
// Entries self-clear when converged (state == WM_IDLE and pending is
// the zero rect).  An entry with state == WM_IDLE but a non-zero pending
// rect has a move queued that has not been issued yet — Tick() drains it
// on the first pass.

enum WmMoveState {
   WM_IDLE = 0,  // Converged: no work to do
   WM_PENDING,   // MoveWindow() called, not yet issued to Win32
   WM_IN_FLIGHT, // SetWindowPos issued, awaiting landing
};

struct WmMoveEntry {
   WmMoveState state = WM_IDLE;
   RECT desired = {}; // Latest rect from the layout engine
   RECT pending = {}; // Overwritten on every MoveWindow call while in flight
   RECT last_issued = {}; // Rect sent to SetWindowPos
   ULONGLONG issue_time = 0;
   int stuck_failures = 0;
   BOOL cross_monitor_trust = FALSE;
};

/**
 * @brief WindowManager — one unified state machine for move convergence.
 *
 * The layout engine calls MoveWindow(hwnd, rect) as the ONLY API.
 * A second MoveWindow while in flight overwrites `pending`.
 * Tick() issues moves, checks landings, drains pending into desired
 * when settled.  Entries self-clear (state → WM_IDLE) when converged.
 *
 * Later absorbs z-order, overlay sync, Bar::SyncAll, Sleep(1) elimination.
 */
class WindowManager {
 public:
   WindowManager();
   ~WindowManager();

   /// Non-copyable.
   WindowManager(const WindowManager &) = delete;
   auto operator=(const WindowManager &) -> WindowManager & = delete;

   /**
    * @brief Request a window move.  The only API the layout engine calls.
    *
    * If the window is already in flight, `pending` is overwritten and the
    * entry stays IN_FLIGHT.  Tick() will drain pending into desired when
    * the current move lands.
    *
    * @param hwnd   Target window handle
    * @param rect   Desired frame rect (destination-monitor physical px)
    * @param shared Context for DPI conversion and monitor lookup
    * @param main   Main-thread context
    */
   void MoveWindow(HWND hwnd, const RECT &rect, struct SharedState *shared,
                   struct MainContext *main);

   /**
    * @brief Run one convergence tick (called from MainLoop).
    *
    * For each entry:
    *   - PENDING → issue SetWindowPos, transition to IN_FLIGHT
    *   - IN_FLIGHT → check GetWindowRect, if landed transition to IDLE,
    *     drain pending if present; if stalled, re-issue.
    *
    * @param shared Context
    * @param main   Main-thread context
    * @return TRUE if any entry is still busy, FALSE if all idle
    */
   auto Tick(struct SharedState *shared, struct MainContext *main) -> BOOL;

   /**
    * @brief Return the stuck-failure count for a window (used by
    *        AdoptStuckLayouts to decide whether to float a refusing window).
    */
   auto StuckFailuresOf(HWND hwnd) -> int;

   /**
    * @brief Clear the stuck-failure count (called by AdoptStuckLayouts after
    *        adopting the window's rect into the layout tree).
    */
   void ClearStuck(HWND hwnd);

   /**
    * @brief Remove the entry for a window that is being destroyed.
    */
   void RemoveWindow(HWND hwnd);

 private:
   static constexpr size_t kInitialCapacity = 64;
   struct Slot {
      HWND hwnd = nullptr;
      WmMoveEntry move = {};
   };
   Slot *slots_ = nullptr;
   size_t count_ = 0;
   size_t capacity_ = 0;
   /// Throttled cadence deadline for re-running focused workspace layout
   /// while any move is in flight or pending.
   ULONGLONG move_check_deadline_ = 0;

   auto Find(HWND hwnd) -> Slot *;
   auto FindOrCreate(HWND hwnd) -> Slot *;

   /// Issue a SetWindowPos for the given entry and transition to IN_FLIGHT.
   static void Issue(Slot *slot, struct SharedState *shared,
                     struct MainContext *main);

   /// Check landing for an IN_FLIGHT entry; transition to IDLE if settled.
   static void CheckLanding(Slot *slot, struct SharedState *shared,
                            struct MainContext *main);
};

#endif /* BFWM_WINDOW_MANAGER_H */
#include "window_manager.h"
#include "../core/main_context.h"
#include "../core/shared_state.h"
#include "../window/window.h"
#include "../workspace/placement.h"
#include "../workspace/workspace.h"

/* MOVE_CHECK_INTERVAL_MS — throttled cadence for re-running the focused
 * workspace layout while a move is in flight. */
#define MOVE_CHECK_INTERVAL_MS 33

auto WindowManager::Tick(struct SharedState *shared,
                          struct MainContext *main) -> BOOL {
   BOOL busy = FALSE;

   /* Scan every window registry entry: if any has a move in flight or a
    * pending issue, the manager is busy. */
   for (const auto &entry : main->windows->Windows()) {
      Window *win = entry.get();
      if (win == nullptr)
         continue;
      if ((win->MoveInFlight() != FALSE) || (win->HasLastIssued() != FALSE)) {
         busy = TRUE;
         break;
      }
   }

   /* Re-run the focused workspace layout while busy so the next desired rect
    * is issued as soon as the in-flight move lands (ConvergeAsyncMoves' job). */
   if ((busy != FALSE) && (main->focused_workspace != nullptr)) {
      ULONGLONG now = GetTickCount64();
      if (now >= main->move_check_deadline) {
         main->move_check_deadline = now + MOVE_CHECK_INTERVAL_MS;
         main->focused_workspace->ApplyLayout(shared, main);
      }
   }

   return busy;
}
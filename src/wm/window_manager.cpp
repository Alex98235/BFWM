#include "window_manager.h"
#include "../bar/bar.h"
#include "../core/main_context.h"
#include "../core/shared_state.h"
#include "../logging/logger.h"
#include "../win/win_utils.h"
#include "../window/border/overlay.h"
#include "../window/window.h"
#include "../workspace/placement.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>

namespace {

constexpr ULONGLONG MOVE_STALL_TIMEOUT_MS = 250;
constexpr ULONGLONG MOVE_CHECK_INTERVAL_MS = 33;

/// True when current_rect matches the target rect within tolerance.
inline auto RectLanded(RECT current, RECT target, int tol) -> BOOL {
   return static_cast<BOOL>(
       (std::abs(static_cast<LONG>(current.left - target.left)) <= tol) &&
       (std::abs(static_cast<LONG>(current.top - target.top)) <= tol) &&
       (std::abs(static_cast<LONG>(current.right - target.right)) <= tol) &&
       (std::abs(static_cast<LONG>(current.bottom - target.bottom)) <= tol));
}

/// Tolerance helper: delegates to the existing DpiRoundingTolerance.
inline int RoundingTol(struct SharedState *shared, struct MainContext *main,
                        HWND hwnd) {
   if ((shared == nullptr) || (main->dpi == nullptr))
      return 0;
   return DpiRoundingTolerance(shared, main, hwnd);
}

} // namespace

/* ------------------------------------------------------------------ */
/*  Ctor / Dtor                                                         */
/* ------------------------------------------------------------------ */

WindowManager::WindowManager() {}

WindowManager::~WindowManager() {
   free(slots_);
}

/* ------------------------------------------------------------------ */
/*  Public API                                                          */
/* ------------------------------------------------------------------ */

void WindowManager::MoveWindow(HWND hwnd, const RECT &rect,
                                struct SharedState * /*shared*/,
                                struct MainContext * /*main*/) {
   Slot *slot = FindOrCreate(hwnd);
   if (slot == nullptr)
      return;

   if (slot->move.state == WM_IDLE) {
      // No move in flight — go straight to PENDING
      slot->move.desired = rect;
      slot->move.pending = {};
      slot->move.state = WM_PENDING;
   } else {
      // In flight — overwrite pending, Tick() will drain on settle
      slot->move.desired = rect;
   }
}

auto WindowManager::Tick(struct SharedState *shared,
                          struct MainContext *main) -> BOOL {
   BOOL busy = FALSE;

   for (size_t i = 0; i < count_; i++) {
      Slot *slot = &slots_[i];
      WmMoveEntry *m = &slot->move;

      // Reclaim dead HWNDs
      if (IsWindow(slot->hwnd) == FALSE) {
         RemoveWindow(slot->hwnd);
         i--;
         continue;
      }

      switch (m->state) {
      case WM_IDLE:
         break;

      case WM_PENDING:
         Issue(slot, shared, main);
         m->state = WM_IN_FLIGHT;
         busy = TRUE;
         break;

      case WM_IN_FLIGHT:
         CheckLanding(slot, shared, main);
         if (m->state == WM_IN_FLIGHT)
            busy = TRUE;
         break;
      }
   }

   /* Re-run focused workspace layout while busy — ensures the next desired
    * rect is computed and fed to MoveWindow as soon as a move lands. */
   if ((busy != FALSE) && (main->focused_workspace != nullptr)) {
      ULONGLONG now = GetTickCount64();
      if (now >= move_check_deadline_) {
         move_check_deadline_ = now + MOVE_CHECK_INTERVAL_MS;
         main->focused_workspace->ApplyLayout(shared, main);
      }
   }

   /* Mid-drag ring sync: while a window is being mouse-resized, the periodic
    * OverlayReconcileAll is skipped. Sync the dragged window's ring directly
    * so the border follows the mouse instead of freezing. */
   if (main->resize_hwnd != nullptr) {
      Window *const drag_win = main->windows->FindByHwnd(main->resize_hwnd);
      if (drag_win != nullptr) {
         drag_win->SyncOverlay(
             static_cast<BOOL>((drag_win->IsFullscreen() == TRUE) ||
                               (drag_win->IsUnmanagedFullscreen() == TRUE)));
      }
   }

   return busy;
}

auto WindowManager::StuckFailuresOf(HWND hwnd) -> int {
   Slot *slot = Find(hwnd);
   return (slot != nullptr) ? slot->move.stuck_failures : 0;
}

void WindowManager::ClearStuck(HWND hwnd) {
   Slot *slot = Find(hwnd);
   if (slot != nullptr)
      slot->move.stuck_failures = 0;
}

void WindowManager::RemoveWindow(HWND hwnd) {
   for (size_t i = 0; i < count_; i++) {
      if (slots_[i].hwnd == hwnd) {
         slots_[i] = slots_[count_ - 1];
         count_--;
         return;
      }
   }
}

/* ------------------------------------------------------------------ */
/*  Internal                                                            */
/* ------------------------------------------------------------------ */

auto WindowManager::Find(HWND hwnd) -> Slot * {
   for (size_t i = 0; i < count_; i++) {
      if (slots_[i].hwnd == hwnd)
         return &slots_[i];
   }
   return nullptr;
}

auto WindowManager::FindOrCreate(HWND hwnd) -> Slot * {
   Slot *s = Find(hwnd);
   if (s != nullptr)
      return s;

   if (count_ == capacity_) {
      size_t new_cap =
          (capacity_ == 0) ? kInitialCapacity : capacity_ * 2;
      auto *new_slots = static_cast<Slot *>(
          realloc(slots_, new_cap * sizeof(Slot)));
      if (new_slots == nullptr)
         return nullptr;
      slots_ = new_slots;
      capacity_ = new_cap;
   }
   slots_[count_].hwnd = hwnd;
   slots_[count_].move = {};
   return &slots_[count_++];
}

void WindowManager::Issue(Slot *slot,
                           struct SharedState *shared,
                           struct MainContext *main) {
   WmMoveEntry *m = &slot->move;
   HWND hwnd = slot->hwnd;

   // Use desired (may have been updated while pending)
   RECT to_issue = m->desired;

   // Cross-monitor detection
   HMONITOR src = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
   HMONITOR dst = MonitorFromRect(&to_issue, MONITOR_DEFAULTTONEAREST);
   m->cross_monitor_trust = static_cast<BOOL>(src != dst);

   IssueRectWithDpiConversion(shared, main, hwnd, dst, to_issue,
                               BFWMApplyLayoutPosition);

   m->last_issued = to_issue;
   m->issue_time = GetTickCount64();
   m->state = WM_IN_FLIGHT;

   // Mark the border overlay dirty so it follows the issued rect
   Window *win = main->windows->FindByHwnd(hwnd);
   if (win != nullptr)
      win->MarkOverlayDirty();
}

void WindowManager::CheckLanding(Slot *slot,
                                  struct SharedState *shared,
                                  struct MainContext *main) {
   WmMoveEntry *m = &slot->move;
   HWND hwnd = slot->hwnd;
   int tol = RoundingTol(shared, main, hwnd);

   RECT current = {};
   if (GetWindowRect(hwnd, &current) == FALSE)
      return; // can't read rect — stay IN_FLIGHT

   if (RectLanded(current, m->last_issued, tol) != FALSE) {
      // Move landed.  If a new desired arrived while in flight, drain it now.
      if (RectLanded(m->desired, m->last_issued, tol) == FALSE) {
         // Desired changed — re-issue immediately
         m->state = WM_PENDING;
      } else {
         // Converged — self-clear
         m->state = WM_IDLE;
         m->issue_time = 0;
         m->stuck_failures = 0;
         m->cross_monitor_trust = FALSE;
      }

      Window *win = main->windows->FindByHwnd(hwnd);
      if (win != nullptr)
         win->MarkOverlayDirty();
      return;
   }

   // Not at the issued rect.  Check cross-monitor trust.
   if (m->cross_monitor_trust != FALSE) {
      HMONITOR cur = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
      HMONITOR dst = MonitorFromRect(&m->last_issued,
                                      MONITOR_DEFAULTTONEAREST);
      if (cur == dst) {
         // Reached destination monitor — clear trust
         m->cross_monitor_trust = FALSE;
      }
   }

   // Stall gate
   ULONGLONG const elapsed = GetTickCount64() - m->issue_time;
   if (elapsed < MOVE_STALL_TIMEOUT_MS)
      return; // still waiting

   // Stalled — re-issue
   m->stuck_failures++;
   m->state = WM_PENDING;
}
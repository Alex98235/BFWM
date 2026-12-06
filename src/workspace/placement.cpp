/**
 * @file placement.c
 * @brief Window placement pipeline.
 *
 * PlacementApply feeds every managed window's desired rect into the
 * WindowManager (which owns backpressure-gated async move convergence).
 * IssueMove is the ungated single-shot variant for OP_MOVE_WINDOW and
 * float-center moves. Both mark the overlay ring dirty so the commit-end
 * flush syncs it to the latest geometry; WindowManager::Tick owns the
 * actual SetWindowPos issues and landing checks, marking the ring dirty
 * on each issue and on each landing.
 */

#include "placement.h"

#include "../core/main_context.h"

#include "../core/shared_state.h"
#include "../dpi/dpi.h"
#include "../logging/logger.h"
#include "../math/rect.h"
#include "../win/win_utils.h"
using namespace bfwm::win;
#include "../window/border/overlay.h"
#include "../window/window.h"
#include "../workspace/workspace.h"
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <dwmapi.h>
#include <minwindef.h>
#include <windows.h>

/// Max time an async move may stay in flight before we re-issue anyway
/// (safety valve so a hung/refusing app can never stall the resize).
enum { MOVE_STALL_TIMEOUT_MS = 250U };

/// Consecutive stalled re-issues (current rect never reached the issued rect)
/// before the layout adopts the window's actual rect, see AdoptStuckLayouts.
/// A count is used rather than a timeout: the re-issue loop refreshes
/// LastIssueTime every MOVE_STALL_TIMEOUT_MS, so any "time since last issue"
/// gate can never mature while the loop runs.
enum { ADOPT_AFTER_FAILURES = 8 };

auto ClassifyPlacementMove(BOOL landed, BOOL stalled) -> PlacementMoveDecision {
   if (landed == TRUE)
      return PLACEMENT_MOVE_ISSUE;
   if (stalled == FALSE)
      return PLACEMENT_MOVE_DEFER;
   /* Stalled without landing: re-issue. The window may have dropped the
    * async message; convergence will catch it when it lands. */
   return PLACEMENT_MOVE_ISSUE;
}

auto ClassifyPinnedFloatDrag(POINT center, int tolerance,
                             const FloatDragMonitor *monitors, size_t count,
                             size_t source_index) -> size_t {
   if ((monitors == nullptr) || (count == 0))
      return source_index;
   size_t const src = (source_index < count) ? source_index : 0;

   // Effective DPI: a registry miss (0) is treated as the 96 base.
   auto dpi = [&monitors](size_t i) -> UINT {
      UINT const d = monitors[i].dpi;
      return (d != 0) ? d : DpiSystem::BaseDpi();
   };

   // The center lies within @p rect expanded by `tolerance` on all four sides.
   auto within_tolerance = [center, tolerance](RECT const &r) -> BOOL {
      return static_cast<BOOL>((center.x >= r.left - tolerance) &&
                               (center.x <= r.right + tolerance) &&
                               (center.y >= r.top - tolerance) &&
                               (center.y <= r.bottom + tolerance));
   };

   // First pass: count the boundary candidates and detect a mixed-DPI pin.
   size_t cand_count = 0;
   UINT first_dpi = 0;
   BOOL have_first = FALSE;
   BOOL mixed = FALSE;
   for (size_t i = 0; i < count; i++) {
      if (within_tolerance(monitors[i].rect) == TRUE) {
         cand_count++;
         UINT const d = dpi(i);
         if (have_first == FALSE) {
            first_dpi = d;
            have_first = TRUE;
         } else if (d != first_dpi) {
            mixed = TRUE;
         }
      }
   }
   if ((cand_count < 2) || (mixed == FALSE))
      return source_index;

   // Second pass: the destination is the single boundary candidate that is
   // not the source — a pinned window can only have crossed from its own
   // workspace's monitor, so geometry alone breaks the tie.
   size_t non_src = src;
   size_t non_src_count = 0;
   for (size_t i = 0; i < count; i++) {
      if ((i != src) && (within_tolerance(monitors[i].rect) == TRUE)) {
         non_src = i;
         non_src_count++;
      }
   }
   if (non_src_count == 1)
      return non_src;
   return source_index;
}

void ClampRectScaledToDpi(RECT *rect, RECT const *logical_rect,
                          RECT const *work_area, UINT dpi) {
   /* Pre-account for the OS bitmap stretch: replace the rect's size with the
    * logical size scaled to the destination DPI, keeping the top-left corner
    * (which the OS preserves through the stretch). dpi <= 96 or unknown (0)
    * is scale 1.0 — a plain clamp. */
   if (dpi > DpiSystem::BaseDpi()) {
      LONG const logical_w = logical_rect->right - logical_rect->left;
      LONG const logical_h = logical_rect->bottom - logical_rect->top;
      rect->right =
          rect->left + DpiSystem::Scale(static_cast<int>(logical_w), dpi);
      rect->bottom =
          rect->top + DpiSystem::Scale(static_cast<int>(logical_h), dpi);
   }
   ClampToRect(*work_area, rect);
}

void ClampRectWithInsets(RECT *rect, RECT const *bounds,
                         FrameInsets const &insets) {
   /* The visible frame is the outer rect shifted inward by the per-side
    * insets (GetWindowRect minus DWMWA_EXTENDED_FRAME_BOUNDS — the invisible
    * resize border). Clamp the visible frame into bounds exactly like
    * ClampToRect (including the stretch-to-fill case), then map back to the
    * outer rect by undoing the insets: the outer rect may extend past the
    * bounds by up to the inset on each side, so the invisible frame goes
    * off-screen instead of leaving a visible gap between the visible frame
    * and the monitor edge. All-zero insets degenerate to a plain
    * ClampToRect. */
   RECT visible = {
       .left = rect->left + insets.left,
       .top = rect->top + insets.top,
       .right = rect->right - insets.right,
       .bottom = rect->bottom - insets.bottom,
   };
   ClampToRect(*bounds, &visible);

   rect->left = visible.left - insets.left;
   rect->top = visible.top - insets.top;
   rect->right = visible.right + insets.right;
   rect->bottom = visible.bottom + insets.bottom;
}

/**
 * @brief Issue a layout move for a window and record it in the WindowManager.
 *
 * The rect is issued through IssueRectWithDpiConversion: a DPI-unaware target
 * on a scaled monitor receives it in its own (logical) coordinate space so the
 * DWM composes it back to the exact physical rect; aware targets and
 * 100%-scale destinations are issued unchanged. The overlay ring is not marked
 * dirty here — WindowManager::Tick owns that on issue and landing.
 *
 * @param win    The window to move
 * @param rect   The desired frame rect (destination-monitor physical px)
 * @param shared The BFWM shared state
 * @param main   The main-thread context (DPI registry for the destination)
 */
void IssueMove(Window const *win, const RECT *rect, struct SharedState *shared,
               struct MainContext *main) {
   main->wm.MoveWindow(win->GetHwnd(), *rect, shared, main);
}

/* DPI-unaware window on a scaled monitor lands a few px off the issued rect
 * and must not be treated as still in flight. */
auto DpiRoundingTolerance(struct SharedState *shared, struct MainContext *main,
                          HWND hwnd) -> int {
   if ((shared == nullptr) || (main->dpi == nullptr))
      return 0;
   /* Aware (PMv1/PMv2/system) targets land at the exact physical rect. */
   BOOL const unaware = BFWMIsWindowDpiUnaware(hwnd);
   if (unaware == FALSE)
      return 0;
   /* Strict at 100%: the logical round-trip is exact, so a tolerance here
    * could mask a genuinely stuck window (keeps behaviour identical to the
    * old exact-equality gate at 96 DPI). */
   float const scale =
       main->dpi->GetScale(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST));
   if (scale <= 1.0F)
      return 0;
   /* Covers the physical<->logical<->physical rounding round-trip (up to one
    * whole logical px per axis at 150%+) plus minor WM_GETMINMAXINFO drift.
    * 3px @150%, 4px @200%, 3px @125%. */
   return std::max(1, (int)std::ceil(scale * 2.0F));
}

auto RectEqualsWithinTolerance(RECT a, RECT b, int tol) -> BOOL {
   if (tol <= 0) {
      return static_cast<BOOL>(a.left == b.left && a.top == b.top &&
                               a.right == b.right && a.bottom == b.bottom);
   }
   return static_cast<BOOL>(std::abs(a.left - b.left) <= tol &&
                            std::abs(a.top - b.top) <= tol &&
                            std::abs(a.right - b.right) <= tol &&
                            std::abs(a.bottom - b.bottom) <= tol);
}

void PlacementApply(Workspace *workspace, struct SharedState *shared,
                    struct MainContext *main) {
   if (workspace->GetEngine() == nullptr)
      return;
   workspace->GetEngine()->apply();

   for (size_t i = 0; i < workspace->Windows().size(); i++) {
      HWND hwnd = workspace->Windows()[i]->GetHwnd();
      if (IsWindowManagedByLayout(workspace->Windows()[i]) == FALSE)
         continue;
      if (BFWMIsWindowShown(hwnd) == FALSE)
         continue;

      BOOL const is_cloaked = BFWMIsWindowCloaked(hwnd);
      if (is_cloaked == TRUE)
         continue;

      RECT desired_rect;
      if (!workspace->GetEngine()->get_rect(hwnd, &desired_rect)) {
         /* Self-healing reconcile: this window is managed by the workspace
          * but absent from the layout engine's tree — an orphan produced
          * when an engine rebuild re-inserts only currently-managed windows
          * and a temporarily-set flag (floating/fullscreen/unmanaged-
          * fullscreen) later clears without a re-insert event. Re-insert it
          * now; the engine's insert only mutates its own tree/list, never
          * workspace->Windows(), so it is safe to call while iterating that
          * vector. */
         workspace->GetEngine()->insert(hwnd, main->focused_hwnd);
         if (!workspace->GetEngine()->get_rect(hwnd, &desired_rect)) {
            Error("No valid rect for window: %p", hwnd);
            continue;
         }
      }

      main->wm.MoveWindow(workspace->Windows()[i]->GetHwnd(), desired_rect,
                          shared, main);
   }
}

void AdoptStuckLayouts(struct SharedState *shared, struct MainContext *main) {
   if ((shared == nullptr) || (main->focused_workspace == nullptr))
      return;

   Workspace *workspace = main->focused_workspace;
   LayoutEngine *engine = workspace->GetEngine();
   if (engine == nullptr)
      return;

   BOOL adopted = FALSE;

   for (Window *win : workspace->Windows()) {
      /* Only a window that has repeatedly failed to land is a candidate. The
       * count is incremented on every stalled re-issue and is
       * immune to the loop resetting LastIssueTime. */
      if (main->wm.StuckFailuresOf(win->GetHwnd()) < ADOPT_AFTER_FAILURES)
         continue;

      RECT current_rect;
      if (GetWindowRect(win->GetHwnd(), &current_rect) == FALSE)
         continue;

      RECT desired;
      if (!engine->get_rect(win->GetHwnd(), &desired))
         continue;

      int const tol = DpiRoundingTolerance(shared, main, win->GetHwnd());
      if (RectEqualsWithinTolerance(current_rect, desired, tol) != 0) {
         /* Window is at its desired rect after all — clear the count. */
         main->wm.ClearStuck(win->GetHwnd());
         continue;
      }

      /* Bind the rect we adopt to the workspace's USABLE area — the rect the
       * layout can actually represent (workspace inset by the edge gap and
       * border strip), not the raw workspace rect. ClampToRect preserves the
       * window's size when it fits and shifts the rect inside the bound, which
       * is exactly the "offset the opposite edge" needed when an app has grown
       * to the monitor edge: the frame keeps the app's size, anchored at the
       * (pinned) boundary, instead of being shrunk and re-fought. */
      RECT usable = workspace->GetUsableRect();
      /* Defensive: a degenerate usable rect would collapse the clamp to zero
       * and corrupt the tree. Fall back to the raw workspace rect if it is
       * ever unset (should not happen — both the ctor and RecalculateRect set
       * it). */
      if ((usable.right <= usable.left) || (usable.bottom <= usable.top))
         usable = workspace->GetWorkspaceRect();
      RECT adopt_rect = current_rect;
      ClampToRect(usable, &adopt_rect);

      /* Re-arm first so a window that cannot be adopted is retried only after
       * another ADOPT_AFTER_FAILURES failed landings, not every loop pass. */
      main->wm.ClearStuck(win->GetHwnd());

      /* Adopt: write the (bounded) window rect into the layout tree — the same
       * adjustment a manual resize performs via CheckResizeSettle. The
       * engine's resize_window_to_rect updates ancestor split ratios so
       * `desired` becomes the window's real rect: the move converges and the
       * convergence pass stops re-issuing. Clamping to the usable rect above
       * keeps the requested rect representable, so the app's size is preserved
       * and anchored at the boundary. A window with no ancestor to redistribute
       * (a lone or root leaf, master, or monocle) cannot be adopted and is left
       * as-is. */
      if (static_cast<int>(engine->resize_window_to_rect(
              win->GetHwnd(), adopt_rect)) != FALSE) {
         adopted = TRUE;
         main->wm.ClearStuck(win->GetHwnd());
         /* The window already sits at its adopted rect — no move is issued.
          * Mark it dirty so the commit-end flush snaps the border. */
         win->MarkOverlayDirty();
         DebugW(L"Adopted window %p (%ls): layout adjusted to its actual rect",
                win->GetHwnd(), win->GetTitle().c_str());
      }
   }

   if (adopted != FALSE) {
      /* The tree changed, so relayout: pull every window onto its new slot
       * and refresh borders. The WindowManager convergence pass handles
       * re-issue for any window that has not landed yet. */
      workspace->ApplyLayout(shared, main);
      /* One toast per pass (not per window) so a multi-window pass can't spam.
       * The per-window detail stays in the Debug terminal log above. */
      Snackbar::Warn(shared, main,
                     L"A window refused its size, adjusting layout to match");
   }
}

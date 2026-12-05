#include "bar/bar.h"
#ifdef DEBUG
#include "debug/crash_dump.h"
#endif
#include "config/action.h"
#include "config/config_paths.h"
#include "config/keybinds.h"
#include "config/lua/parser.h"
#include "core/action_dispatcher.h"
#include "core/bfwm_def.h"
#include "core/main_context.h"
#include "core/shared_state.h"
#include "core/sync.h"
#include "core/worker_context.h"
#include "dpi/dpi.h"
#include "input/actions/handlers.h"
#include "input/keystroke.h"
#include "input/queue.h"
#include "logging/logger.h"
#include "monitor/monitor.h"
#include "notification/snackbar.h"
#include "system/system_status.h"
#include "transaction/transaction.h"
#include "tray/tray.h"
#include "win/com_raii.h"
#include "win/win_error.h"
#include "window/border/overlay.h"
#include "window/events/events.h"
#include "wm/wm_worker.h"
#include "workspace/placement.h"
#include "workspace/workspace.h"
#include <clocale>
#include <consoleapi.h>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <errhandlingapi.h>
#include <handleapi.h>
#include <memory>
#include <minwindef.h>
#include <processthreadsapi.h>
#include <stringapiset.h>
#include <synchapi.h>
#include <sysinfoapi.h>
#include <windef.h>
#include <windows.h>
#include <winerror.h>
#include <winnls.h>
#include <winnt.h>

namespace {

/* ------------------------------------------------------------------ */
/*  Console control handler. Traps Ctrl+C so the main loop can      */
/*  exit cleanly instead of the process being killed.                 */
/* ------------------------------------------------------------------ */
inline MainContext *g_main = nullptr;
inline WorkerContext *g_worker = nullptr;

/* Next deadline for the periodic overlay reconcile pass (OverlayReconcileAll).
 * Mirrors the monitor-reconcile deadline pattern; the pass itself lives in
 * MainLoop and is gated on this tick, skipping drags/suspend. */
inline ULONGLONG overlay_reconcile_deadline = 0;

// NOLINTNEXTLINE
inline BOOL WINAPI CtrlHandler(DWORD dwCtrlType) {
   if (dwCtrlType == CTRL_C_EVENT) {
      Debug("Ctrl+C received, signalling main loop to exit");
      g_main->running = FALSE;
      /* Enqueue a dummy keystroke to unblock DequeueKeystroke()
         which may be waiting on the semaphore. */
      Keystroke const dummy = {};
      g_worker->keystroke_queue.Enqueue(dummy);
      return TRUE;
   }
   return FALSE; /* let the default handler deal with other events */
}

/* ------------------------------------------------------------------ */
/*  Register every action handler with the ActionDispatcher.          */
/*  Called once during startup before the main event loop.            */
/* ------------------------------------------------------------------ */
inline void RegisterActionHandlers() {
   ActionDispatcherRegister(ActionSpawn, HandleSpawn);
   ActionDispatcherRegister(ActionExec, HandleExec);
   ActionDispatcherRegister(ActionKillActive, HandleKillActive);
   ActionDispatcherRegister(ActionMinimize, HandleMinimize);
   ActionDispatcherRegister(ActionFullscreen, HandleFullscreen);
   ActionDispatcherRegister(ActionToggleFloat, HandleToggleFloat);
   ActionDispatcherRegister(ActionMoveWindow, HandleMoveWindow);
   ActionDispatcherRegister(ActionFocus, HandleFocus);
   ActionDispatcherRegister(ActionWorkspace, HandleWorkspace);
   ActionDispatcherRegister(ActionMoveToWorkspace, HandleMoveToWorkspace);
   ActionDispatcherRegister(ActionResizeWindow, HandleResizeWindow);
   ActionDispatcherRegister(ActionSplit, HandleSplit);
   ActionDispatcherRegister(ActionSwapSplit, HandleSwapSplit);
   ActionDispatcherRegister(ActionLayout, HandleLayout);
   ActionDispatcherRegister(ActionCycleLayout, HandleCycleLayout);
   ActionDispatcherRegister(ActionToggleGaps, HandleToggleGaps);
   ActionDispatcherRegister(ActionCustom, HandleCustom);
   ActionDispatcherRegister(ActionReloadConfig, HandleReloadConfig);
   ActionDispatcherRegister(ActionMoveWorkspaceToMonitor,
                            HandleMoveWorkspaceToMonitor);
}

/* ------------------------------------------------------------------ */
/*  Look up the keystroke in the dictionary and execute all actions   */
/*  via the pluggable ActionDispatcher.                               */
/* ------------------------------------------------------------------ */
enum {
   MAIN_BUF_SIZE = 1024,
   RECONCILE_INTERVAL_MS = 500,
   RECONCILE_RESUME_DELAY_MS = 1500,
   RECONCILE_MAX_WAIT_MS = 5000,
};

/// Throttled cadence of the async-move convergence pass (see
/// ConvergeAsyncMoves).
#define MOVE_CHECK_INTERVAL_MS 33U

/**
 * @brief Converge async moves at a throttled cadence while any layout move is
 *        in flight or pending.
 *
 * When a layout move was issued but has not yet landed (app slower than the
 * keystroke cadence), re-runs the layout for the focused workspace so the gate
 * in PlacementApply issues the latest desired rect as soon as the in-flight
 * move lands, guaranteeing the window ends exactly where the layout says even
 * after the last keystroke. Stops automatically: moves_in_flight is cleared
 * once every window has settled. ApplyLayout self-wraps a transaction
 * when not already in one, so no explicit transaction calls are needed here.
 *
 * @param shared The shared state
 * @param main   The main-thread context
 */
inline void ConvergeAsyncMoves(SharedState *shared, MainContext *main) {
   if ((main->moves_in_flight != 0) &&
       GetTickCount64() >= main->move_check_deadline) {
      main->move_check_deadline = GetTickCount64() + MOVE_CHECK_INTERVAL_MS;
      if (main->focused_workspace != nullptr) {
         main->focused_workspace->ApplyLayout(shared, main);
      }
   }
}

/**
 * @brief Present the bars: destroy + recreate every bar window to match the
 *        current config (composition root — the only module that may depend on
 *        bar.h besides bar.c and BFWM_context.c).
 *
 * Runs when a BAR_UPDATE_RECREATE request is consumed; destroyed bars are
 * rebuilt from shared->config.bar_cfg, disabled bars are torn down. Called
 * before the first full render, so a RECREATE raised during init is consumed on
 * the first MainLoop iteration.
 *
 * @param shared The shared state
 * @param main   The main-thread context
 */
inline void PresentBars(SharedState *shared, MainContext *main) {
   for (size_t index = 0; index < main->monitors->Size(); index++) {
      Monitor *mon = main->monitors->At(index);
      if (shared->config.bar_cfg.enabled) {
         if (mon->GetBar() != nullptr)
            mon->ResetBar();
         mon->SetBar(
             std::make_unique<Bar>(mon, &shared->config.bar_cfg, shared, main));
         if (!mon->GetBar()->Init()) {
            /* keep object alive for retry */
         }
      } else {
         if (mon->GetBar() != nullptr) {
            mon->ResetBar();
         }
      }
   }
}

inline void DispatchKeybind(SharedState *shared, MainContext *main,
                            Keystroke const *queued) {
   const KBDLLHOOKSTRUCT *key = &queued->key;

   if (key->vkCode == VK_CONTROL || key->vkCode == VK_SHIFT ||
       key->vkCode == VK_MENU) {
      return; // skip bare modifiers
   }

   auto const *actions = KBDFind(shared->keybinds, *queued);
   if (actions == nullptr)
      return;

   // The generation check after each dispatch catches actions becoming
   // stale when the dictionary is rebuilt mid-loop (e.g. HandleReloadConfig).
   size_t const gen = shared->keybinds.generation;
   for (const auto &action : *actions) {
      if ((queued->repeat == TRUE) && (action->repeatable == FALSE))
         continue;
      ActionDispatcherDispatch(shared, main, action.get());
      if (shared->keybinds.generation != gen)
         break;
   }
}

using BFWMCliArgs = struct {
   BOOL no_bar;
   BOOL notify_mode;
   const char *notify_text;
   const char *custom_config_path;
};

// NOLINTNEXTLINE
inline auto ParseCliArgs(int argc, char *argv[]) -> BFWMCliArgs {
   BFWMCliArgs args = {
       .no_bar = FALSE,
       .notify_mode = FALSE,
       .notify_text = nullptr,
       .custom_config_path = nullptr,
   };
   for (int index = 1; index < argc; index++) {
      if (strcmp(argv[index], "--no-bar") == 0) {
         args.no_bar = TRUE;
      } else if (strcmp(argv[index], "--notify") == 0 && index + 1 < argc) {
         args.notify_mode = TRUE;
         args.notify_text = argv[++index];
      } else if (strcmp(argv[index], "--config") == 0 && index + 1 < argc) {
         args.custom_config_path = argv[++index];
      }
   }
   return args;
}

inline auto HandleInstanceGuard(HANDLE mutex, BOOL notify_mode,
                                const char *notify_text) -> int {
   (void)mutex;
   if (GetLastError() != ERROR_ALREADY_EXISTS)
      return 0;

   if ((notify_mode == TRUE) && notify_text != nullptr) {
      std::wstring wtext;
      int const wlen =
          MultiByteToWideChar(CP_UTF8, 0, notify_text, -1, nullptr, 0);
      if (wlen > 0) {
         wtext.resize(static_cast<size_t>(wlen));
         MultiByteToWideChar(CP_UTF8, 0, notify_text, -1, wtext.data(), wlen);
      }
      HWND notify_window = FindWindowW(SNACKBAR_NOTIFY_CLASS, nullptr);
      if (notify_window != nullptr) {
         COPYDATASTRUCT cds = {
             .dwData = 0,
             .cbData = static_cast<DWORD>(wtext.size() * sizeof(wchar_t)),
             .lpData = wtext.data(),
         };
         SendMessageW(notify_window, WM_COPYDATA, 0,
                      reinterpret_cast<LPARAM>(&cds));
      } else {
         ErrorW(L"BFWM is running but notify window not found\n");
      }
   } else {
      ErrorW(L"BFWM is already running\n");
   }
   return 1;
}

/** Default max log file size before truncation on next launch. */
#define MAX_LOG_SIZE (1LL * 1024 * 1024) /* 1 MiB */

inline void InitLogger() {
   setlocale(LC_ALL, "");
   static Logger logger;
   SetGlobalLogger(&logger);
#ifdef DEBUG
   logger.SetLevel(LogLevel::Debug);
#else
   logger.SetLevel(LogLevel::Warn);
#endif
   logger.UseColor(true);
   logger.UseTimestamps(true);

   /* Log to %APPDATA%\BFWM\bfwm.log (per-user install). */
   std::string log_path;
   log_path.resize(MAIN_BUF_SIZE, '\0');
   DWORD const ret = ExpandEnvironmentStringsA(BFWM_LOG_PATH, log_path.data(),
                                               log_path.size());
   if (ret == 0 || ret > log_path.size()) {
      Error("ExpandEnvironmentStringsA failed for log path: %lu",
            GetLastError());
      return;
   }
   log_path.resize(ret - 1);

   /* Ensure the log directory exists (it may be missing if the user
      deleted their config). ERROR_ALREADY_EXISTS means it is present. */
   std::string log_dir;
   log_dir.resize(MAIN_BUF_SIZE, '\0');
   DWORD const dir_ret = ExpandEnvironmentStringsA(
       "%APPDATA%\\BFWM", log_dir.data(), log_dir.size());
   if (dir_ret == 0 || dir_ret > log_dir.size()) {
      Error("ExpandEnvironmentStringsA failed for log directory: %lu",
            GetLastError());
      return;
   }
   log_dir.resize(dir_ret - 1);
   if (CreateDirectoryA(log_dir.c_str(), nullptr) == FALSE &&
       GetLastError() != ERROR_ALREADY_EXISTS) {
      Error("Could not create log directory: %s", log_dir.c_str());
      return;
   }

   const char *mode = "a";

   /* Truncate the log file if it exceeds MAX_LOG_SIZE */
   WIN32_FILE_ATTRIBUTE_DATA file_info;
   if (GetFileAttributesExA(log_path.c_str(), GetFileExInfoStandard,
                            &file_info) == TRUE) {
      LARGE_INTEGER file_size;
      file_size.HighPart = static_cast<LONG>(file_info.nFileSizeHigh);
      file_size.LowPart = file_info.nFileSizeLow;
      if (file_size.QuadPart > MAX_LOG_SIZE) {
         mode = "w";
      }
   }

   if (logger.OpenLogFile(log_path.c_str(), mode)) {
      logger.SetLogToFile(true);
      if (mode[0] == 'w') {
         Info("Log file exceeded %lld byte limit, truncated", MAX_LOG_SIZE);
      }
   } else {
      Error("Could not open log file for writing");
   }
}

inline auto LoadConfig(SharedState *shared, WorkerContext *worker,
                       MainContext *main, const BFWMCliArgs *args) -> BOOL {
   std::string config_path;
   if (args->custom_config_path != nullptr) {
      config_path = args->custom_config_path;
   } else {
      config_path.resize(MAIN_BUF_SIZE, '\0');
      if (ResolveConfigPath("config.lua", config_path.data(),
                            config_path.size())) {
         config_path.resize(strlen(config_path.c_str()));
      } else {
         Snackbar::Warn(shared, main,
                        L"No custom config found. Using default values");
         config_path.clear();
      }
   }
   LuaConfigLoad(&main->lua, shared, main, config_path.data());

   if (args->no_bar == TRUE)
      shared->config.bar_cfg.enabled = FALSE;

   main->running = TRUE;

   g_main = main;
   g_worker = worker;
   if (SetConsoleCtrlHandler(CtrlHandler, TRUE) == FALSE)
      BFWMLogLastError("SetConsoleCtrlHandler failed");

   if (!WMWorkerRun(worker, main)) {
      BFWMLogLastError("Could not start worker thread");
      return FALSE;
   }
   BFWMSetup(shared, worker, main);
   return TRUE;
}

inline void ProcessWindowMessages(SharedState *shared, MainContext *main) {
   MSG msg;
   while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE) == TRUE) {
      if (msg.message == WM_APP_DISPLAYCHANGE) {
         main->reconcile_pending = TRUE;
         main->reconcile_deadline = GetTickCount64() + RECONCILE_INTERVAL_MS;
         if (main->reconcile_attempt == 0U)
            main->reconcile_attempt = main->reconcile_deadline;
         continue;
      }

      if (msg.message == WM_APP_SUSPEND) {
         main->suspended = TRUE;
         main->pre_sleep_monitor_count = main->monitors->Size();
         continue;
      }

      if (msg.message == WM_APP_RESUME) {
         main->suspended = FALSE;
         SystemStatusShutdown();
         SystemStatusInit();
         Bar::ResetPollTimers(shared, main);
         main->reconcile_pending = TRUE;
         main->reconcile_deadline =
             GetTickCount64() + RECONCILE_RESUME_DELAY_MS;
         main->reconcile_attempt = main->reconcile_deadline;
         Bar::UpdateAll(shared, main);
         continue;
      }
      // force-focus a specific window (from auto-focus guard)
      if (msg.message == WM_FORCE_FOCUS) {
         FocusWindow(reinterpret_cast<HWND>(msg.wParam), shared, main);
         continue;
      }
      // desktop click (from mouse hook): focus the closest window of the
      // clicked monitor's active workspace.
      if (msg.message == WM_APP_DESKTOP_CLICK) {
         POINT point;
         point.x = static_cast<LONG>(msg.lParam & 0xFFFFFFFFLL);
         point.y = static_cast<LONG>((msg.lParam >> 32) & 0xFFFFFFFFLL);
         WorkspaceHandleDesktopClick(shared, main, point);
         continue;
      }
      // focus-follows-mouse hover (from mouse hook).
      if (msg.message == WM_APP_MOUSE_HOVER) {
         POINT point;
         point.x = static_cast<LONG>(msg.lParam & 0xFFFFFFFFLL);
         point.y = static_cast<LONG>((msg.lParam >> 32) & 0xFFFFFFFFLL);
         WorkspaceHandleMouseHover(shared, main, point);
         continue;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
   }
}

inline void ProcessReconcile(SharedState *shared, MainContext *main) {
   if ((main->reconcile_pending == 0) ||
       GetTickCount64() < main->reconcile_deadline)
      return;

   // Purge windows whose HWND died or was reused (e.g. across sleep/wake)
   // before any cloak/layout work touches them.
   Overlay::ReclaimStaleWindows(shared, main);

   // Exclusive-fullscreen games switch display modes without firing any
   // window event (only WM_DISPLAYCHANGE), so the transition is invisible to
   // the event hooks and the window stays marked as managed. Refresh
   // fullscreen/maximize state for all windows before the reconcile's window
   // handling so a genuinely fullscreen window is not cloaked or re-tiled —
   // re-tiling an exclusive-fullscreen window forces it out of exclusive mode
   // (e.g. CS2 minimizing on every launch).
   main->transaction.Begin();
   {
      ScopedLock const lock(main->lock);
      RefreshFullscreenStates(shared, main);
   }
   BFWMTransactionCommit(shared, main);

   ReconcileMonitors(shared, main);
   ULONGLONG const waited = GetTickCount64() - main->reconcile_attempt;
   if (main->pre_sleep_monitor_count > 0 &&
       main->monitors->Size() < main->pre_sleep_monitor_count &&
       waited < RECONCILE_MAX_WAIT_MS) {
      main->reconcile_deadline = GetTickCount64() + RECONCILE_INTERVAL_MS;
   } else {
      main->reconcile_pending = FALSE;
      main->reconcile_attempt = 0;
      main->pre_sleep_monitor_count = 0;
      if (!main->monitors->Empty())
         Bar::UpdateAll(shared, main);
   }
}

inline void ProcessKeystrokes(SharedState *shared, WorkerContext *worker,
                              MainContext *main) {
   Keystroke queued;
   BOOL processed = FALSE;
   // Drain the queue fully: every key still applies (repeats and distinct keys
   // alike), each through the same dispatch path, but only ONE transaction
   // commit at the end. A per-key commit would throttle key rate to
   // 1/commit-time and let the cap-8 drop-oldest queue drop distinct keys
   // during a slow hold.
   while (worker->keystroke_queue.Dequeue(queued)) {
      if (processed == FALSE) {
         main->transaction.Begin();
         processed = TRUE;
      }
      DispatchKeybind(shared, main, &queued);
   }
   if (processed == TRUE) {
      BFWMTransactionCommit(shared, main);
   } else {
      Sleep(1);
   }
}

inline void MainLoop(SharedState *shared, WorkerContext *worker,
                     MainContext *main) {
   while (main->running == TRUE) {
      DrainEventQueue(shared, worker, main);
      ProcessWindowMessages(shared, main);
      ProcessReconcile(shared, main);
      /* Periodic overlay reconcile: guarantees ring convergence within
       * RECONCILE_INTERVAL_MS regardless of dropped events, async z-ops, or
       * missed fullscreen transitions. Skipped during drags/suspend and for a
       * short window after a keyboard resize key (resize_hwnd only tracks
       * mouse drags, so without this guard the tick can inject an extra commit
       * mid keyboard-resize). */
      if (GetTickCount64() >= overlay_reconcile_deadline &&
          main->resize_hwnd == nullptr && (main->suspended == FALSE)) {
         Overlay::OverlayReconcileAll(shared, main);
         /* Periodic harvest of windows that were DWM-cloaked at creation and
          * missed registration (e.g. GPU-accelerated terminals like Rio).
          * EnumWindows is O(n) in top-level windows, so it shares the 500 ms
          * cadence of the reconcile tick.  Newly registered windows will have
          * their overlays reconciled on the next tick. */
         HarvestMissedWindows(shared, main);
         overlay_reconcile_deadline = GetTickCount64() + RECONCILE_INTERVAL_MS;
         /* Bar visibility sync: fullscreen flags may have changed during the
          * re-derivation pass (F11 / Alt+Enter that fire no event). Run after
          * the overlay reconcile has updated window state, so the bar follows
          * the new flags on the same cadence. */
         Bar::SyncAll(shared, main);
      }
      /* Mid-drag ring sync: the reconcile tick is skipped while
       * resize_hwnd is set, so no periodic path drives ring position.
       * Sync the dragged window's ring directly — overlay_sync_position
       * reads DWMWA_EXTENDED_FRAME_BOUNDS and early-exits (one DWM call)
       * when the rect is unchanged. */
      if (main->resize_hwnd != nullptr) {
         Window *const drag_win = main->windows->FindByHwnd(main->resize_hwnd);
         if (drag_win != nullptr) {
            drag_win->SyncOverlay(
                static_cast<BOOL>((drag_win->IsFullscreen() == TRUE) ||
                                  (drag_win->IsUnmanagedFullscreen() == TRUE)));
         }
      }

      ProcessKeystrokes(shared, worker, main);

      /* Converge async moves at a throttled cadence while any layout move is
       * in flight or pending. Stops automatically: moves_in_flight is cleared
       * once every window has settled. */
      ConvergeAsyncMoves(shared, main);

      /* Deadline backstop for the focus intent: retires an armed intent whose
       * planned target never landed. */
      main->focus_intent.Expire();

      /* Adopt stuck layouts: if a window on the focused workspace keeps
       * refusing its assigned rect (an app that self-resizes), write its actual
       * rect into the layout tree via the engine's resize_window_to_rect so
       * `desired` matches reality. This ends the re-issue loop instead of
       * fighting the app; the relayout that follows issues the moves that pull
       * the affected windows onto their new slots. */
      AdoptStuckLayouts(shared, main);

      CheckPendingKills(shared, main);

      Snackbar::Tick(shared, main);

      /* Consume the DPI-update port: a monitor's DPI changed, so refresh every
       * monitor's reserved bar height (config is logical; the stored value is
       * physical), re-derive every workspace rect, and recreate the bars. */
      if (main->dpi_update == TRUE) {
         for (size_t i = 0; i < main->monitors->Size(); i++) {
            Monitor *mon = main->monitors->At(i);
            // Scaling changes the taskbar's physical height, so the cached
            // work area is stale until it is re-read from the OS.
            mon->RefreshWorkArea();
            mon->SetBarHeight(main->dpi->ScaleForMonitor(
                mon->GetHandle(), shared->config.bar_height));
         }
         RecalculateAllWorkspaceRects(shared, main);
         /* Rects changed; relayout the active workspace on every monitor so
          * PlacementApply issues the rescaled window moves. Active-only scope
          * mirrors ReloadConfig / PushGapConfigToAllWorkspaces. */
         for (size_t i = 0; i < main->monitors->Size(); i++) {
            Monitor const *mon = main->monitors->At(i);
            Workspace *active = mon->GetActiveWorkspace();
            if (active != nullptr)
               active->ApplyLayout(shared, main);
         }
         BarUpdateRequest(main, BAR_UPDATE_RECREATE);
         main->dpi_update = FALSE;
      }

      /* Consume the bar-update port: recreate bars first (RECREATE), then
       * invalidate so the fresh bars paint immediately. Deferred to the end of
       * the iteration because BarUpdate/BarUpdateAll only invalidate — the
       * paint happens on the next WM_PAINT pump. */
      if (main->bar_update != BAR_UPDATE_NONE) {
         if (main->bar_update == BAR_UPDATE_RECREATE) {
            PresentBars(shared, main);
         }
         Bar::UpdateAll(shared, main);
         main->bar_update = BAR_UPDATE_NONE;
      }

      {
         ScopedLock const lock(main->lock);
         if (main->running == 0) {
            break;
         }
      }
   }
}

inline void ShutdownBFWM(SharedState *shared, MainContext *main) {
   if (!WMWorkerStop(main))
      BFWMLogLastError("Could not stop worker thread");

   RestoreFullscreenWindows(shared, main);
   RestoreDesktopState(shared, main);
   BFWMFree(shared, main);
   SystemStatusShutdown();
   /* COM teardown (CoUninitialize) is owned by the ComInitGuard in main(), so
    * it is balanced on every exit path — including early returns. */

   /* The Logger singleton flushes and closes its log file on destruction. */
}

/// Attach to console if AND ONLY IF this process was launched from a
/// console/terminal. The shell does not wait for BFWM however, so all
/// output gets mangled with the prompt that follows...
inline void TryAttachParentConsole() {
   // If std handles are already valid (redirected to a file/pipe), leave them.
   HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
   if (out != nullptr && out != INVALID_HANDLE_VALUE)
      return;

   if (AttachConsole(ATTACH_PARENT_PROCESS) == FALSE)
      return;

   freopen("CONOUT$", "w", stdout);
   freopen("CONOUT$", "w", stderr);
   freopen("CONIN$", "r", stdin);
}
} // namespace

auto main(int argc, char *argv[]) -> int {
   // Declare Per-Monitor V2 DPI awareness FIRST, before any window creation
   // or GDI use. The manifest also declares it, so
   // SetProcessDpiAwarenessContext legitimately fails with ERROR_ACCESS_DENIED
   // when the loader already applied awareness from the manifest — capture the
   // error code before InitLogger() clobbers the thread's last-error state.
   BOOL const dpi_aware = DpiSystem::Init();
   DWORD const dpi_init_error = (dpi_aware == FALSE) ? GetLastError() : 0;

   TryAttachParentConsole();
   InitLogger();

   if (dpi_aware == FALSE) {
      if (DpiSystem::IsPerMonitorAware() != FALSE) {
         // Expected: the manifest already made the process per-monitor aware
         // before main(), so the runtime declaration is a redundant no-op.
         Debug("DpiSystem::Init skipped - already per-monitor aware via "
               "manifest (SetProcessDpiAwarenessContext error %lu)",
               static_cast<unsigned long>(dpi_init_error));
      } else {
         Error("DpiSystem::Init failed (error %lu); process is not per-monitor "
               "DPI aware - display scaling will be incorrect",
               static_cast<unsigned long>(dpi_init_error));
      }
   }

#ifdef DEBUG
   CrashDumpInit();
#endif

   ComInitGuard const com_guard;
   if (FAILED(com_guard.hr())) {
      Error("CoInitializeEx failed (hr=0x%08lx)",
            static_cast<unsigned long>(com_guard.hr()));
   }

   BFWMCliArgs const args = ParseCliArgs(argc, argv);

   HANDLE instance_mutex = CreateMutexW(nullptr, TRUE, L"Local\\BFWM-Instance");
   if (HandleInstanceGuard(instance_mutex, args.notify_mode,
                           args.notify_text) == TRUE) {
      CloseHandle(instance_mutex);
      return 1;
   }

   if (args.notify_mode == TRUE) {
      ErrorW(L"BFWM is not running\n");
      CloseHandle(instance_mutex);
      return 1;
   }

   RegisterActionHandlers();

   SharedState shared;
   WorkerContext worker;
   MainContext main;
   worker.shared = &shared;
   worker.main = &main;
   BFWMInit(&shared, &main);
   shared.main_thread_id = GetCurrentThreadId();
   main.instance_mutex = instance_mutex;

   if (LoadConfig(&shared, &worker, &main, &args) == FALSE) {
      BFWMFree(&shared, &main);
      return 1;
   }

   TrayInit(&shared, &worker, &main);

   MainLoop(&shared, &worker, &main);
   TrayShutdown();
   ShutdownBFWM(&shared, &main);
   return 0;
}

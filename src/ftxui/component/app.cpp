// Copyright 2020 Arthur Sonzogni. All rights reserved.
// Use of this source code is governed by the MIT license that can be found in
// the LICENSE file.
#include <algorithm>  // for any_of, copy, max, min
#include <array>      // for array
#include <atomic>
#include <chrono>  // for operator-, milliseconds, operator>=, duration, common_type<>::type, time_point
#include <csignal>  // for signal, SIGTSTP, SIGABRT, SIGWINCH, raise, SIGFPE, SIGILL, SIGINT, SIGSEGV, SIGTERM, __sighandler_t, size_t
#include <cstddef>
#include <cstdint>
#include <cstdio>  // for fileno, stdin
#include <cstdlib>  // for getenv
#include <ftxui/component/app.hpp>
#include <ftxui/component/fullscreen_presenter.hpp>
#include <ftxui/component/task.hpp>  // for Task, Closure, AnimationTask
#include <ftxui/screen/screen.hpp>  // for Cell, Screen::Cursor, Screen, Screen::Cursor::Hidden
#include <functional>        // for function
#include <initializer_list>  // for initializer_list
#include <iostream>  // for cout, ostream, operator<<, basic_ostream, endl, flush
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stack>  // for stack
#include <string>
#include <string_view>
#include <tuple>  // for ignore
#include <thread>  // for thread, sleep_for
#include <tuple>   // for _Swallow_assign, ignore
#include <type_traits>
#include <utility>  // for move, swap
#include <variant>  // for visit, variant
#include <vector>   // for vector

#include "ftxui/component/animation.hpp"  // for TimePoint, Clock, Duration, Params, RequestAnimationFrame
#include "ftxui/component/captured_mouse.hpp"  // for CapturedMouse, CapturedMouseInterface
#include "ftxui/component/component_base.hpp"  // for ComponentBase
#include "ftxui/component/event.hpp"           // for Event
#include "ftxui/component/loop.hpp"            // for Loop
#include "ftxui/component/multi_receiver_buffer.hpp"
#include "ftxui/component/task_runner.hpp"
#include "ftxui/component/terminal_input_parser.hpp"  // for TerminalInputParser
#include "ftxui/dom/node.hpp"                         // for Node, Render
#include "ftxui/screen/cell.hpp"                      // for Cell
#include "ftxui/screen/string.hpp"                    // for string_width
#include "ftxui/screen/string_internal.hpp"  // for EatCodePoint, IsAmbiguousWidth, IsCombining
#include "ftxui/screen/terminal.hpp"                  // for Dimensions, Size
#include "ftxui/screen/util.hpp"                      // for util::clamp
#include "ftxui/util/autoreset.hpp"                   // for AutoReset

#if defined(_WIN32)
#define DEFINE_CONSOLEV2_PROPERTIES
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <poll.h>
#include <sys/poll.h>
#include <sys/types.h>
#include <termios.h>  // for tcsetattr, termios, tcgetattr, TCSANOW, cc_t, ECHO, ICANON, VMIN, VTIME
#include <unistd.h>  // for STDIN_FILENO, STDOUT_FILENO, read
#endif

#if defined(__EMSCRIPTEN__)
#include <emscripten.h>
#endif

namespace ftxui {

#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
namespace {

// Optional raw-key debug log. The FTXUI_KEYLOG_PATH environment variable is
// the sole switch: when it names a non-empty path that can be opened, every
// POSIX input read() is appended in hexadecimal to that file. The sink opens
// lazily on first use and stays open for the process lifetime.
void MaybeKeylogRead(const char* data, std::size_t size) {
  static FILE* keylog = [] {
    const char* keylog_path = std::getenv("FTXUI_KEYLOG_PATH");
    FILE* opened = (keylog_path && *keylog_path)
                       ? std::fopen(keylog_path, "a")
                       : nullptr;
    if (opened) {
      std::fprintf(opened, "=== FTXUI PID %d ===\n", getpid());
      std::fflush(opened);
    }
    return opened;
  }();
  if (!keylog) {
    return;
  }
  for (std::size_t i = 0; i < size; ++i) {
    std::fprintf(keylog, "%02x ",
                 static_cast<unsigned char>(data[i]));
  }
  std::fprintf(keylog, "\n");
  std::fflush(keylog);
}

}  // namespace
#endif

enum class AppDimension {
  FitComponent,
  Fixed,
  Fullscreen,
  TerminalOutput,
};

namespace animation {
void RequestAnimationFrame() {
  auto* screen = App::Active();
  if (screen) {
    screen->RequestAnimationFrame();
  }
}
}  // namespace animation

#if defined(__EMSCRIPTEN__)
extern "C" {
EMSCRIPTEN_KEEPALIVE
void ftxui_on_resize(int columns, int rows) {
  Terminal::SetFallbackSize({
      columns,
      rows,
  });
  std::raise(SIGWINCH);
}
}
#endif

// This state has no public constructor or exposed identity. Every field is
// protected by the owning Internal's terminal_flush_mutex_. Handles keep only
// inert state alive, never the App, Loop, component or terminal installation.
struct App::TerminalFlushState {
  explicit TerminalFlushState(App* screen) : screen_(screen) {}
  App* const screen_;
  bool flushed_ = false;
  bool receipt_taken_ = false;
  bool consumed_ = false;
};

struct App::Internal {
  App* public_;

  App* suspended_screen_ = nullptr;
  const AppDimension dimension_;
  const bool use_alternative_screen_;

  bool track_mouse_ = true;

  std::string set_cursor_position_;
  std::string reset_cursor_position_;

  std::atomic<bool> quit_{false};
  // Read by worker-thread TryPost() callers, so it stays atomic.
  std::atomic<bool> installed_{false};
  bool animation_requested_ = false;
  animation::TimePoint previous_animation_time_;

  int cursor_x_ = 1;
  int cursor_y_ = 1;

  std::uint64_t frame_count_ = 0;
  bool mouse_captured = false;
  bool previous_frame_resized_ = false;

  // Rows retained by the fullscreen differential presenter; all other App
  // modes keep upstream behavior.
  std::vector<std::string> previous_frame_lines_;
  int previous_frame_cursor_x_ = 0;
  int previous_frame_cursor_y_ = 0;
  Screen::Cursor::Shape previous_frame_cursor_shape_ =
      Screen::Cursor::Hidden;
  bool previous_frame_cursor_valid_ = false;
  bool physical_framebuffer_valid_ = false;
  std::array<std::uint32_t, 2>
      gnu_screen_width_probe_replies_to_discard_{};
  bool gnu_screen_ambiguous_width_fallback_ = false;
  // Physical-to-render column shift introduced by the symmetric GNU Screen
  // guard (0 normally, 1 while the left mirror column is reserved). Input
  // coordinates are translated back by this amount before delivery.
  int gnu_screen_render_origin_x_ = 0;

  bool frame_valid_ = false;

  // A retained physical frame may have one unconsumed flush source. Cached
  // Draw skips keep that same frame; every actual new Render revokes it.
  std::mutex terminal_flush_mutex_;
  std::shared_ptr<TerminalFlushState> terminal_flush_frame_;
  // Points only into the current Draw stack while its component Render runs.
  // A nested Draw must never substitute its later candidate for that stack.
  std::shared_ptr<TerminalFlushState>* terminal_flush_capture_target_ = nullptr;
  std::thread::id terminal_flush_thread_;
  // Covers the COMPLETE non-cached Draw, including public DOM virtuals,
  // native streambuf callbacks and on_draw. Nested output taints the entire
  // active family: no inner source may escape before its outer output ends.
  std::size_t terminal_flush_draw_depth_ = 0U;
  bool terminal_flush_draw_tainted_ = false;
  void InvalidateTerminalFlush() noexcept;
  void BeginTerminalFlushDraw() noexcept;
  void EndTerminalFlushDraw(
      const std::shared_ptr<TerminalFlushState>& frame, bool succeeded) noexcept;

  class TerminalFlushDrawScope final {
   public:
    explicit TerminalFlushDrawScope(Internal& owner) noexcept : owner_(owner) {
      owner_.BeginTerminalFlushDraw();
    }
    ~TerminalFlushDrawScope() {
      owner_.EndTerminalFlushDraw(frame_, succeeded_);
    }
    void Complete(const std::shared_ptr<TerminalFlushState>& frame,
                  bool succeeded) noexcept {
      frame_ = frame;
      succeeded_ = succeeded;
    }
    TerminalFlushDrawScope(const TerminalFlushDrawScope&) = delete;
    TerminalFlushDrawScope& operator=(const TerminalFlushDrawScope&) = delete;

   private:
    Internal& owner_;
    std::shared_ptr<TerminalFlushState> frame_;
    bool succeeded_ = false;
  };

  bool force_handle_ctrl_c_ = true;
  bool force_handle_ctrl_z_ = true;

  int cursor_reset_shape_ = 1;

  // Piped input handling state (POSIX only)
  bool handle_piped_input_ = true;
  bool is_stdin_a_tty_ = false;
  bool is_stdout_a_tty_ = false;
  // File descriptor for /dev/tty, used for piped input handling.
  int tty_fd_ = -1;

  std::string terminal_name_ = "unknown";
  int terminal_version_ = 0;

  std::string terminal_emulator_name_ = "unknown";
  std::string terminal_emulator_version_ = "unknown";

  std::vector<int> terminal_capabilities_;

  // Selection API:
  CapturedMouse selection_pending_;
  struct SelectionData {
    int start_x = -1;
    int start_y = -1;
    int end_x = -2;
    int end_y = -2;
    bool empty = true;
    // Whether the pointer placed the anchor inside the selection scroll
    // region, attaching it to the content drawn there.
    bool start_attached = false;
    bool end_attached = false;
    bool operator==(const SelectionData& other) const {
      if (empty && other.empty) {
        return true;
      }
      if (empty || other.empty) {
        return false;
      }
      return start_x == other.start_x && start_y == other.start_y &&
             end_x == other.end_x && end_y == other.end_y &&
             start_attached == other.start_attached &&
             end_attached == other.end_attached;
    }
    bool operator!=(const SelectionData& other) const {
      return !(*this == other);
    }
  };
  SelectionData selection_data_;
  SelectionData selection_data_previous_;
  std::unique_ptr<Selection> selection_;
  std::function<void()> selection_on_change_;
  std::function<void()> selection_on_end_;
  bool selection_end_pending_ = false;
  std::function<void(int, int)> selection_auto_scroll_;
  // Region drawing the content selection anchors attach to; unset for the
  // whole screen.
  std::optional<Box> selection_scroll_region_;
  // Set by ScrollSelection while an event is handled: that event keeps the
  // selection even when handled.
  bool selection_scrolled_ = false;

  Component component_;

  // Pre-existing in Internal:
  TerminalInputParser terminal_input_parser;
  task::TaskRunner task_runner;
  std::chrono::time_point<std::chrono::steady_clock> last_char_time =
      std::chrono::steady_clock::now();
#if defined(_WIN32)
  // A bounded INPUT_RECORD read may split one UTF-16 surrogate pair.
  std::wstring pending_windows_utf16;
#endif
  std::string output_buffer;

  class ThrottledRequest {
   public:
    ThrottledRequest(App::Internal* internal, std::function<void()> send)
        : internal_(internal), send_(std::move(send)) {}

    void Request(bool force = false) {
      if (!internal_->is_stdin_a_tty_) {
        return;
      }

      if (force) {
        Send();
        return;
      }

      // Allow only one pending request at a time. This is to avoid flooding the
      // terminal with requests.
      if (HasPending()) {
        return;
      }

      const auto now = std::chrono::steady_clock::now();
      if (now - last_request_time_ < std::chrono::milliseconds(500)) {
        // Too soon since the last request. Skip it: the request must be sent
        // synchronously from Draw(), right after the cursor is moved to the
        // frame's origin, so that the terminal's reply reflects that
        // position. Draw() calls Request() again on the next frame, so the
        // request isn't lost, only delayed.
        return;
      }

      Send();
    }

    void OnReply() { pending_request_ = false; }

    bool HasPending() const {
      if (!pending_request_) {
        return false;
      }
      const auto now = std::chrono::steady_clock::now();
      return now - last_sent_time_ < std::chrono::seconds(5);
    }

   private:
    void Send() {
      last_sent_time_ = std::chrono::steady_clock::now();
      last_request_time_ = last_sent_time_;
      pending_request_ = true;
      send_();
    }

    App::Internal* internal_;
    std::function<void()> send_;
    bool pending_request_ = false;
    std::chrono::steady_clock::time_point last_request_time_ =
        std::chrono::steady_clock::now() - std::chrono::hours(1);
    std::chrono::steady_clock::time_point last_sent_time_ =
        std::chrono::steady_clock::now() - std::chrono::hours(1);
  };

  ThrottledRequest cursor_position_request;

  MultiReceiverBuffer<Event> event_buffer;
  std::unique_ptr<MultiReceiverBuffer<Event>::Receiver> main_loop_receiver;

  Internal(App* app, AppDimension dimension, bool use_alternative_screen);

  void ExitNow();
  void Install();
  void Uninstall();
  void PreMain();
  void PostMain();
  bool HasQuitted();
  void RunOnce(const Component& component);
  void RunOnceBlocking(Component component);
  void HandleTask(Component component, Task& task);
  bool HandleSelection(bool handled, Event event);
  Box CurrentSelectionScrollRegion() const;
  void PlaceSelectionEnd(int x, int y);
  std::unique_ptr<Selection> MakeSelection() const;
  void Draw(Component component);
  void NotifyPublicPostAccepted() noexcept;
  void NotifyDraw(std::chrono::nanoseconds elapsed, bool rendered) noexcept;

  // The enabled flags keep disabled instrumentation to one atomic branch.
  // Callback copies are protected separately and invoked after unlocking.
  std::atomic<unsigned int> performance_observer_flags_{0U};
  std::mutex performance_observer_mutex_;
  ScreenInteractivePerformanceObserver performance_observer_;
  std::string ResetCursorPosition();
  void RequestCursorPosition(bool force = false);
  void TerminalSend(std::string_view);
  bool TerminalFlush();
  void FlushMouseTrackingDisableAndDrainInput();
  void InstallPipedInputHandling();
  void InstallTerminalInfo();
  void ApplyTerminalInfo(bool gnu_screen_session);
  bool defer_terminal_info_ = false;
  void Signal(int signal);
  size_t FetchTerminalEvents(
      size_t maximum_input_units = std::numeric_limits<size_t>::max());
  void PostAnimationTask();
};

namespace {

App* g_active_screen = nullptr;  // NOLINT

constexpr unsigned int kPerformancePublicPost = 1U << 0U;
constexpr unsigned int kPerformanceDraw = 1U << 1U;
constexpr size_t kTerminalInputDrainBudget = 16U * 1024U;
constexpr auto kMouseExitFenceMaximum = std::chrono::milliseconds(100);

std::stack<Closure> on_exit_functions;  // NOLINT

bool IsTerminalFamily(const char* term, std::string_view family) {
  if (term == nullptr) {
    return false;
  }
  const std::string_view name{term};
  if (name == family) {
    return true;
  }
  return name.size() > family.size() &&
         name.substr(0, family.size()) == family &&
         (name[family.size()] == '-' || name[family.size()] == '.');
}

bool IsGnuScreenSession() {
  const char* screen_session = std::getenv("STY");
  if (screen_session != nullptr && *screen_session != '\0') {
    return true;
  }
  // tmux traditionally advertises a screen-* TERM value. Prefer its explicit
  // session marker so GNU Screen-specific lifecycle handling is not applied
  // to tmux unless Screen is genuinely the outer multiplexer (and STY remains
  // present above).
  const char* tmux_session = std::getenv("TMUX");
  if (tmux_session != nullptr && *tmux_session != '\0') {
    return false;
  }
  return IsTerminalFamily(std::getenv("TERM"), "screen");
}

bool IsTerminalMultiplexerSession() {
  const char* tmux_session = std::getenv("TMUX");
  if (tmux_session != nullptr && *tmux_session != '\0') {
    return true;
  }
  if (IsGnuScreenSession()) {
    return true;
  }
  return IsTerminalFamily(std::getenv("TERM"), "tmux");
}

char AmbiguousWidthAsciiFallback(uint32_t codepoint) {
  switch (codepoint) {
    case 0x2010:  // Hyphen.
    case 0x2013:  // En dash.
    case 0x2014:  // Em dash.
    case 0x2015:  // Horizontal bar.
      return '-';
    case 0x2022:  // Bullet.
    case 0x2026:  // Horizontal ellipsis.
    case 0x00b7:  // Middle dot.
      return '.';
    case 0x203a:  // Single right-pointing angle quotation mark.
    case 0x2192:  // Rightwards arrow.
    case 0x25b6:  // Right-pointing triangle.
    case 0x25b7:
      return '>';
    case 0x2190:  // Leftwards arrow.
    case 0x25c0:  // Left-pointing triangle.
    case 0x25c1:
      return '<';
    case 0x2191:  // Upwards arrow.
    case 0x25b2:  // Up-pointing triangle.
    case 0x25b3:
      return '^';
    case 0x2193:  // Downwards arrow.
    case 0x25bc:  // Down-pointing triangle.
    case 0x25bd:
      return 'v';
    // Keep the thinking pulse recognizable without changing cell width:
    // ◇ -> ◈ -> ◆ -> ◈ becomes . -> + -> * -> +.
    case 0x25c7:  // White diamond.
      return '.';
    case 0x25c8:  // White diamond containing black small diamond.
      return '+';
    case 0x25c6:  // Black diamond.
      return '*';
    // Map the complete request-spinner family, including the two neutral-EAW
    // companions, to one coherent ASCII rotation using |, /, -, and \.
    case 0x25d0:  // Circle with left half black.
      return '|';
    case 0x25d3:  // Circle with upper half black.
      return '/';
    case 0x25d1:  // Circle with right half black.
      return '-';
    case 0x25d2:  // Circle with lower half black.
      return '\\';
    default:
      break;
  }

  // Keep borders recognizable without letting GNU Screen and its outer
  // terminal disagree about the width of box-drawing cells.
  if (codepoint >= 0x2500 && codepoint <= 0x257f) {
    switch (codepoint) {
      case 0x2500:
      case 0x2501:
      case 0x2504:
      case 0x2505:
      case 0x2508:
      case 0x2509:
      case 0x254c:
      case 0x254d:
      case 0x2550:
      case 0x2574:
      case 0x2576:
      case 0x2578:
      case 0x257a:
      case 0x257c:
      case 0x257e:
        return '-';
      case 0x2502:
      case 0x2503:
      case 0x2506:
      case 0x2507:
      case 0x250a:
      case 0x250b:
      case 0x254e:
      case 0x254f:
      case 0x2551:
      case 0x2575:
      case 0x2577:
      case 0x2579:
      case 0x257b:
      case 0x257d:
      case 0x257f:
        return '|';
      default:
        return '+';
    }
  }
  if (codepoint >= 0x2580 && codepoint <= 0x259f) {
    return '#';
  }
  if (codepoint >= 0x2800 && codepoint <= 0x28ff) {
    return '.';
  }
  if (codepoint >= 0x25a0 && codepoint <= 0x25ff) {
    return '*';
  }
  return '?';
}

bool IsAmbiguousWidthAnimationCompanion(uint32_t codepoint) {
  // U+25D0/U+25D1 are EAW=Ambiguous while U+25D2/U+25D3 are Neutral,
  // despite all four forming one animation. Convert the neutral pair whenever
  // the ambiguous-width fallback is active so the spinner never alternates
  // between ASCII and Unicode frames.
  return codepoint == 0x25d2 || codepoint == 0x25d3;
}

void ApplyAmbiguousWidthFallback(Screen& screen) {
  for (int y = 0; y < screen.dimy(); ++y) {
    for (int x = 0; x < screen.dimx(); ++x) {
      auto& cell = screen.CellAt(x, y);
      if (cell.character.empty() || string_width(cell.character) != 1) {
        continue;
      }
      size_t offset = 0;
      uint32_t base_codepoint = 0;
      bool base_codepoint_found = false;
      while (offset < cell.character.size()) {
        size_t end = offset;
        uint32_t codepoint = 0;
        if (!EatCodePoint(cell.character, offset, &end, &codepoint) ||
            end <= offset) {
          break;
        }
        offset = end;
        if (IsCombining(codepoint)) {
          continue;
        }
        base_codepoint = codepoint;
        base_codepoint_found = true;
        break;
      }
      if (!base_codepoint_found ||
          (!IsAmbiguousWidth(base_codepoint) &&
           !IsAmbiguousWidthAnimationCompanion(base_codepoint))) {
        continue;
      }
      cell.character.assign(
          1, AmbiguousWidthAsciiFallback(base_codepoint));
    }
  }
}

void OnExit() {
  while (!on_exit_functions.empty()) {
    on_exit_functions.top()();
    on_exit_functions.pop();
  }
}

// CSI: Control Sequence Introducer
const std::string CSI = "\x1b[";  // NOLINT
                                  //
// DCS: Device Control String
const std::string DCS = "\x1bP";  // NOLINT

// ST: String Terminator
const std::string ST = "\x1b\\";  // NOLINT

// DECRQSS: Request Status String
// DECSCUSR: Set Cursor Style
const std::string DECRQSS_DECSCUSR = DCS + "$q q" + ST;  // NOLINT

// DEC: Digital Equipment Corporation
enum class DECMode : std::uint16_t {
  kLineWrap = 7,
  kCursor = 25,

  kMouseX10 = 9,
  kMouseVt200 = 1000,
  kMouseVt200Highlight = 1001,

  kMouseBtnEventMouse = 1002,
  kMouseAnyEvent = 1003,

  kMouseUtf8 = 1005,
  kMouseSgrExtMode = 1006,
  kMouseUrxvtMode = 1015,
  kMouseSgrPixelsMode = 1016,
  kAlternateScreen = 1049,
};

// Device Status Report (DSR) {
enum class DSRMode : std::uint8_t {
  kCursor = 6,
};

std::string Serialize(const std::vector<DECMode>& parameters) {
  bool first = true;
  std::string out;
  for (const DECMode parameter : parameters) {
    if (!first) {
      out += ";";
    }
    out += std::to_string(int(parameter));
    first = false;
  }
  return out;
}

// DEC Private Mode Set (DECSET)
std::string Set(const std::vector<DECMode>& parameters) {
  return CSI + "?" + Serialize(parameters) + "h";
}

// DEC Private Mode Reset (DECRST)
std::string Reset(const std::vector<DECMode>& parameters) {
  return CSI + "?" + Serialize(parameters) + "l";
}

// Device Status Report (DSR)
std::string DeviceStatusReport(DSRMode ps) {
  return CSI + std::to_string(int(ps)) + "n";
}

class CapturedMouseImpl : public CapturedMouseInterface {
 public:
  explicit CapturedMouseImpl(std::function<void(void)> callback)
      : callback_(std::move(callback)) {}
  ~CapturedMouseImpl() override { callback_(); }
  CapturedMouseImpl(const CapturedMouseImpl&) = delete;
  CapturedMouseImpl(CapturedMouseImpl&&) = delete;
  CapturedMouseImpl& operator=(const CapturedMouseImpl&) = delete;
  CapturedMouseImpl& operator=(CapturedMouseImpl&&) = delete;

 private:
  std::function<void(void)> callback_;
};

#if !defined(_WIN32)
std::atomic<int> g_signal_exit_count = 0;    // NOLINT
std::atomic<int> g_signal_stop_count = 0;    // NOLINT
std::atomic<int> g_signal_resize_count = 0;  // NOLINT
#else
std::atomic<int> g_signal_exit_count = 0;  // NOLINT
#endif

// Tracks whether the terminal is currently configured in raw mode.
// Used to prevent double-restoration in emergency and normal exits.
std::atomic<bool> g_terminal_is_raw{false};

// Stores the last received deferred signal (e.g. SIGINT, SIGTERM) to be
// re-raised during uninstallation/exit.
std::atomic<int> g_last_signal{0};  // NOLINT

#if defined(_WIN32)
using SignalHandler = void (*)(int);
// Stores the original signal handlers before FTXUI installed its own.
std::map<int, SignalHandler> g_old_signal_handlers;

// Stores the original console modes to restore them during exit.
DWORD g_original_stdout_mode = 0;
DWORD g_original_stdin_mode = 0;
bool g_has_original_console_mode = false;
#else
// Stores the original sigaction structures before FTXUI installed its own.
std::map<int, struct sigaction> g_old_sigactions;

// Stores the original termios terminal settings to restore them during exit.
struct termios g_original_termios;
bool g_has_original_termios = false;
int g_tty_fd = -1;
#endif

// Restores the original signal handler for the given signal and re-raises it.
// Async-signal-safe function.
void RestoreSignalHandlerAndRaise(int signal) {
#if defined(_WIN32)
  auto it = g_old_signal_handlers.find(signal);
  auto old_handler = (it != g_old_signal_handlers.end()) ? it->second : SIG_DFL;
  std::signal(signal, old_handler);
#else
  auto it = g_old_sigactions.find(signal);
  if (it != g_old_sigactions.end()) {
    sigaction(signal, &it->second, nullptr);
  } else {
    struct sigaction sa;
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(signal, &sa, nullptr);
  }
#endif
  std::raise(signal);
}

// Emergency terminal state restoration.
// Async-signal-safe function.
void RestoreTerminalEmergency() {
  if (!g_terminal_is_raw.exchange(false)) {
    return;
  }
#if defined(_WIN32)
  if (g_has_original_console_mode) {
    auto stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
    auto stdin_handle = GetStdHandle(STD_INPUT_HANDLE);
    SetConsoleMode(stdout_handle, g_original_stdout_mode);
    SetConsoleMode(stdin_handle, g_original_stdin_mode);
  }
#else
  if (g_has_original_termios && g_tty_fd >= 0) {
    const char restore_seq[] =
        "\x1b[?2026l"  // End a partially written synchronized frame first,
                       // so the sequences below take effect immediately.
        "\x1b[?1006l"  // Disable SGR mouse tracking.
        "\x1b[?1015l"  // Disable Urxvt mouse tracking.
        "\x1b[?1003l"  // Disable all motion mouse tracking.
        "\x1b[?1000l"  // Disable normal mouse tracking.
        "\x1b[?7h"     // Enable line wrapping.
        "\x1b[?1049l"  // Switch to normal screen buffer.
        "\x1b[?2004l"  // Disable bracketed-paste mode.
        "\x1b[<u"      // Pop Kitty keyboard enhancement levels.
        "\x1b[>4m"     // Reset modifyOtherKeys mode.
        "\x1b[0m"       // Reset character attributes.
        "\x1b[?25h";   // Show cursor.
    std::ignore = write(STDOUT_FILENO, restore_seq, sizeof(restore_seq) - 1);
    tcsetattr(g_tty_fd, TCSANOW, &g_original_termios);
  }
#endif
}

// Async signal safe function
void RecordSignal(int signal) {
  switch (signal) {
    // Abnormal termination (e.g. abort() or assertion failure).
    case SIGABRT:
    // Erroneous arithmetic operation (e.g. division by zero).
    case SIGFPE:
    // Illegal instruction.
    case SIGILL:
    // Invalid memory reference (segmentation fault).
    case SIGSEGV:
#if !defined(_WIN32)
    // Bus error (e.g. bad memory access alignment).
    case SIGBUS:
    // Bad system call.
    case SIGSYS:
    // Terminal quit (e.g. Ctrl-\, produces core dump).
    case SIGQUIT:
    // Hangup detected on controlling terminal or death of controlling
    // process. A terminal application must restore the terminal and die
    // with the original signal instead of unwinding into a normal exit.
    case SIGHUP:
#endif
    {
      RestoreTerminalEmergency();
      RestoreSignalHandlerAndRaise(signal);
      break;
    }

    // Terminal interrupt (e.g. Ctrl-C).
    case SIGINT:
    // Termination request.
    case SIGTERM:
      g_last_signal.store(signal);
      g_signal_exit_count++;
      break;

#if !defined(_WIN32)
    // Terminal stop signal (e.g. Ctrl-Z).
    case SIGTSTP:  // NOLINT
      g_signal_stop_count++;
      break;

    // Terminal window size change.
    case SIGWINCH:  // NOLINT
      g_signal_resize_count++;
      break;
#endif

    default:
      break;
  }
}

void ExecuteSignalHandlers() {
  if (g_last_signal.load() != 0) {
    App::Private::Signal(*g_active_screen, SIGABRT);
  }

  int signal_exit_count = g_signal_exit_count.exchange(0);
  while (signal_exit_count--) {
    App::Private::Signal(*g_active_screen, SIGABRT);
  }

#if !defined(_WIN32)
  int signal_stop_count = g_signal_stop_count.exchange(0);
  while (signal_stop_count--) {
    App::Private::Signal(*g_active_screen, SIGTSTP);
  }

  int signal_resize_count = g_signal_resize_count.exchange(0);
  while (signal_resize_count--) {
    App::Private::Signal(*g_active_screen, SIGWINCH);
  }
#endif
}

void InstallSignalHandler(int sig) {
#if defined(_WIN32)
  auto old_signal_handler = std::signal(sig, RecordSignal);
  g_old_signal_handlers[sig] = old_signal_handler;
  on_exit_functions.emplace(
      [=] { std::ignore = std::signal(sig, old_signal_handler); });
#else
  struct sigaction sa;
  sa.sa_handler = RecordSignal;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_RESTART;
  struct sigaction old_sa;
  sigaction(sig, &sa, &old_sa);
  g_old_sigactions[sig] = old_sa;
  on_exit_functions.emplace([=] { sigaction(sig, &old_sa, nullptr); });
#endif
}

// Moves a selection anchor lying outside of |region| onto its edge, like the
// selection saturation does: an anchor above the region continues the
// selection from its first cell, and one below it up to its last cell.
void ClampSelectionAnchor(const Box& region, int& x, int& y) {
  if (y < region.y_min) {
    x = region.x_min;
    y = region.y_min;
  } else if (y > region.y_max) {
    x = region.x_max;
    y = region.y_max;
  } else {
    x = std::clamp(x, region.x_min, region.x_max);
  }
}

}  // namespace

App::Internal::Internal(App* app,
                        AppDimension dimension,
                        bool use_alternative_screen)
    : public_(app),
      dimension_(dimension),
      use_alternative_screen_(use_alternative_screen),
      terminal_input_parser([&](Event event) {
        event_buffer.Push(std::move(event));
      }),
      cursor_position_request(this, [this] {
        TerminalSend(DeviceStatusReport(DSRMode::kCursor));
      }) {
  main_loop_receiver = event_buffer.CreateReceiver();
}

void App::Internal::InvalidateTerminalFlush() noexcept {
  std::scoped_lock lock(terminal_flush_mutex_);
  terminal_flush_capture_target_ = nullptr;
  terminal_flush_frame_.reset();
  if (terminal_flush_draw_depth_ != 0U) terminal_flush_draw_tainted_ = true;
}

void App::Internal::BeginTerminalFlushDraw() noexcept {
  std::scoped_lock lock(terminal_flush_mutex_);
  if (terminal_flush_draw_depth_ == 0U) terminal_flush_draw_tainted_ = false;
  else terminal_flush_draw_tainted_ = true;
  ++terminal_flush_draw_depth_;
  terminal_flush_capture_target_ = nullptr;
  terminal_flush_frame_.reset();
}

void App::Internal::EndTerminalFlushDraw(
    const std::shared_ptr<TerminalFlushState>& frame, bool succeeded) noexcept {
  std::scoped_lock lock(terminal_flush_mutex_);
  // Seal only when the OUTERMOST full Draw has successfully finished. A DOM,
  // streambuf or advisory callback may have run another Loop/Draw after the
  // component Render window closed; neither its inner source nor this outer
  // source can then claim to be an unambiguous current physical frame.
  if (terminal_flush_draw_depth_ == 1U && !terminal_flush_draw_tainted_ &&
      frame && frame == terminal_flush_frame_ && succeeded && installed_ &&
      !quit_ && frame->screen_ == public_) {
    frame->flushed_ = true;
  } else {
    terminal_flush_frame_.reset();
  }
  if (terminal_flush_draw_tainted_) {
    // Reentrant native output can also invalidate retained presenter rows.
    // Recovery is event-driven through the next ordinary Draw, not a new
    // callback/task pump, and can request its own real native flush again.
    frame_valid_ = false;
    physical_framebuffer_valid_ = false;
  }
  terminal_flush_capture_target_ = nullptr;
  --terminal_flush_draw_depth_;
  if (terminal_flush_draw_depth_ == 0U) terminal_flush_draw_tainted_ = false;
}

void App::Internal::ExitNow() {
  quit_ = true;
  InvalidateTerminalFlush();
}

void App::Internal::Install() {
  InvalidateTerminalFlush();
  frame_valid_ = false;
  // Entering a new terminal-mode lifetime invalidates what the retained
  // presenter believes is physically visible. This also covers
  // WithRestoredIO() and reusing one App for multiple Loop() calls, where the
  // dimensions and serialized frame may otherwise remain identical.
  physical_framebuffer_valid_ = false;

  // Flush the buffer for stdout to ensure whatever the user has printed before
  // is fully applied before we start modifying the terminal configuration. This
  // is important, because we are using two different channels (stdout vs
  // termios/WinAPI) to communicate with the terminal emulator below. See
  // https://github.com/ArthurSonzogni/FTXUI/issues/846
  TerminalFlush();

  InstallPipedInputHandling();

  // After uninstalling the new configuration, flush it to the terminal to
  // ensure it is fully applied:
  on_exit_functions.emplace([this] { TerminalFlush(); });

  // Install signal handlers to restore the terminal state on exit. The default
  // signal handlers are restored on exit.
  for (const int signal : {SIGTERM, SIGSEGV, SIGINT, SIGILL, SIGABRT, SIGFPE}) {
    InstallSignalHandler(signal);
  }

// Save the old terminal configuration and restore it on exit.
#if defined(_WIN32)
  // Enable VT processing on stdout and stdin
  auto stdout_handle = GetStdHandle(STD_OUTPUT_HANDLE);
  auto stdin_handle = GetStdHandle(STD_INPUT_HANDLE);

  DWORD out_mode = 0;
  DWORD in_mode = 0;
  GetConsoleMode(stdout_handle, &out_mode);
  GetConsoleMode(stdin_handle, &in_mode);
  g_original_stdout_mode = out_mode;
  g_original_stdin_mode = in_mode;
  g_has_original_console_mode = true;
  on_exit_functions.push([=] { SetConsoleMode(stdout_handle, out_mode); });
  on_exit_functions.push([=] { SetConsoleMode(stdin_handle, in_mode); });

  // https://docs.microsoft.com/en-us/windows/console/setconsolemode
  const int enable_virtual_terminal_processing = 0x0004;
  const int disable_newline_auto_return = 0x0008;
  out_mode |= enable_virtual_terminal_processing;
  out_mode |= disable_newline_auto_return;

  // https://docs.microsoft.com/en-us/windows/console/setconsolemode
  const int enable_line_input = 0x0002;
  const int enable_echo_input = 0x0004;
  const int enable_virtual_terminal_input = 0x0200;
  const int enable_window_input = 0x0008;
  in_mode &= ~enable_echo_input;
  in_mode &= ~enable_line_input;
  in_mode |= enable_virtual_terminal_input;
  in_mode |= enable_window_input;

  SetConsoleMode(stdin_handle, in_mode);
  SetConsoleMode(stdout_handle, out_mode);
#else  // POSIX (Linux & Mac)
  for (const int signal :
       {SIGWINCH, SIGTSTP, SIGBUS, SIGSYS, SIGQUIT, SIGHUP}) {
    InstallSignalHandler(signal);
  }

  struct termios terminal;  // NOLINT
  tcgetattr(tty_fd_, &terminal);
  g_original_termios = terminal;
  g_tty_fd = tty_fd_;
  g_has_original_termios = true;
  on_exit_functions.emplace([terminal = terminal, tty_fd_ = tty_fd_] {
    // Restoring canonical input and echo must discard anything that reached
    // the line discipline at the teardown boundary. TCSANOW preserves those
    // bytes, allowing one late mouse report to be echoed once by the kernel
    // and then interpreted a second time by the caller's shell.
    tcsetattr(tty_fd_, TCSAFLUSH, &terminal);
  });

  // Enabling raw terminal input mode
  terminal.c_iflag &= ~IGNBRK;  // Disable ignoring break condition
  terminal.c_iflag &= ~BRKINT;  // Disable break causing input and output to be
                                // flushed
  terminal.c_iflag &= ~PARMRK;  // Disable marking parity errors.
  terminal.c_iflag &= ~ISTRIP;  // Disable stripping 8th bit off characters.
  terminal.c_iflag &= ~INLCR;   // Disable mapping NL to CR.
  terminal.c_iflag &= ~IGNCR;   // Disable ignoring CR.
  terminal.c_iflag &= ~ICRNL;   // Disable mapping CR to NL.
  terminal.c_iflag &= ~IXON;    // Disable XON/XOFF flow control on output

  terminal.c_lflag &= ~ECHO;    // Disable echoing input characters.
  terminal.c_lflag &= ~ECHONL;  // Disable echoing new line characters.
  terminal.c_lflag &= ~ICANON;  // Disable Canonical mode.
  terminal.c_lflag &= ~ISIG;    // Disable sending signal when hitting:
                                // -     => DSUSP
                                // - C-Z => SUSP
                                // - C-C => INTR
                                // - C-d => QUIT
  terminal.c_lflag &= ~IEXTEN;  // Disable extended input processing
  terminal.c_cflag |= CS8;      // 8 bits per byte

  terminal.c_cc[VMIN] = 0;   // Minimum number of characters for non-canonical
                             // read.
  terminal.c_cc[VTIME] = 0;  // Timeout in deciseconds for non-canonical read.

  tcsetattr(tty_fd_, TCSANOW, &terminal);

#endif

  // The cursor restore is registered before every mode-enable push below so
  // the LIFO exit stack emits it last: DEC resets, then the fcode mode
  // resets, then the cursor, then the final flush (a downstream protocol
  // contract verified by fcode's blink-protocol gate).
  on_exit_functions.emplace([this] {
    TerminalSend("\033[?25h");  // Enable cursor.
    if (is_stdout_a_tty_) {
      TerminalSend("\033[" + std::to_string(cursor_reset_shape_) + " q");
    }
  });

  // Enable xterm modifyOtherKeys mode 2 so modified keys (Shift+Enter,
  // Alt+Enter, etc.) emit distinguishable CSI-u or modifyOtherKeys sequences
  // instead of the bare CR. Terminals without this private-mode support
  // ignore the sequence harmlessly.
  TerminalSend("\x1b[>4;2m");
  on_exit_functions.emplace([this] { TerminalSend("\x1b[>4m"); });

  // Enable the Kitty keyboard protocol (CSI-u disambiguate mode, flag 1) so
  // modern terminals that ignore modifyOtherKeys — GNOME Terminal/VTE,
  // Windows Terminal, Alacritty, kitty, WezTerm, Konsole, etc. — also emit
  // distinguishable CSI-u sequences for modified keys like Shift+Enter.
  // The parser translates unmodified CSI-u keys (Enter, Tab, Esc, Ctrl+letter,
  // Alt+letter) back to their traditional byte representations so existing
  // event handling continues to work; modified keys (Shift+Enter, etc.) pass
  // through as SPECIAL events for the application to intercept.
  // Terminals without Kitty support ignore the push sequence harmlessly.
  TerminalSend("\x1b[>1u");
  on_exit_functions.emplace([this] {
    TerminalSend("\x1b[<u");  // Pop all enhancement levels.
  });

  // Enable bracketed-paste mode so terminals wrap pasted content (and
  // bracketed-paste key bindings) in ESC[200~ ... ESC[201~ markers. The
  // parser then treats enclosed newlines as literal text rather than Return.
  TerminalSend("\x1b[?2004h");
  on_exit_functions.emplace([this] { TerminalSend("\x1b[?2004l"); });

  auto enable = [&](const std::vector<DECMode>& parameters) {
    TerminalSend(Set(parameters));
    on_exit_functions.emplace(
        [this, parameters] { TerminalSend(Reset(parameters)); });
  };

  auto disable = [&](const std::vector<DECMode>& parameters) {
    TerminalSend(Reset(parameters));
    on_exit_functions.emplace(
        [this, parameters] { TerminalSend(Set(parameters)); });
  };

  if (use_alternative_screen_) {
    enable({
        DECMode::kAlternateScreen,
    });
  }

  disable({
      DECMode::kLineWrap,
  });

  if (track_mouse_) {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
    // Pop after the four mouse resets below, but before line wrapping,
    // alternate-screen state, and termios are restored. This closes the
    // interval in which motion reports already emitted by the terminal could
    // otherwise become ordinary shell input after Ctrl+Q.
    on_exit_functions.emplace(
        [this] { FlushMouseTrackingDisableAndDrainInput(); });
#endif
    enable({DECMode::kMouseVt200});
    enable({DECMode::kMouseAnyEvent});
    enable({DECMode::kMouseUrxvtMode});
    enable({DECMode::kMouseSgrExtMode});
  }

  // After installing the new configuration, flush it to the terminal to
  // ensure it is fully applied:
  TerminalFlush();

  InstallTerminalInfo();

  quit_ = false;

  // Mark installed before posting the first animation task: TryPost() drops
  // tasks while the screen is not installed, and the initial animation task
  // is what triggers the first frame in RunOnce().
  installed_ = true;
  g_terminal_is_raw = true;

  // The initial frame trigger is internal machinery, not a public post:
  // enqueue it directly so it neither depends on the admission edge nor
  // notifies the post observer, then arm the delayed chain whose reposts go
  // through the public path and are observable there.
  task_runner.PostTask([this] {
    if (component_) {
      Task task = AnimationTask();
      HandleTask(component_, task);
    }
  });
  task_runner.PostDelayedTask([this] { PostAnimationTask(); },
                              std::chrono::milliseconds(15));
}

void App::Internal::Uninstall() {
  installed_ = false;
  InvalidateTerminalFlush();

  // During shutdown, wait for all of the replies.
  if (is_stdin_a_tty_ && is_stdout_a_tty_) {
    auto closing_receiver =
        event_buffer.CreateReceiverAt(main_loop_receiver->index());
    auto start = std::chrono::steady_clock::now();
    while (cursor_position_request.HasPending()) {
      FetchTerminalEvents();

      while (closing_receiver->Has()) {
        const auto event = closing_receiver->Pop();
        if (event.is_cursor_position()) {
          cursor_x_ = event.cursor_x();
          cursor_y_ = event.cursor_y();
          cursor_position_request.OnReply();
        }
      }

      task_runner.RunUntilIdle();

      if (std::chrono::steady_clock::now() - start >
          std::chrono::milliseconds(400)) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  OnExit();
  // Keep emergency restoration armed through the bounded mouse-input drain
  // and every terminal-mode callback above. Only clear it after termios (or
  // the Windows console mode) has actually been restored.
  g_terminal_is_raw = false;
}

void App::Internal::PreMain() {
  // Suspend previously active screen:
  if (g_active_screen) {
    std::swap(suspended_screen_, g_active_screen);
    // Reset cursor position to the top of the screen and clear the screen.
    suspended_screen_->internal_->TerminalSend(
        suspended_screen_->internal_->ResetCursorPosition());
    suspended_screen_->ResetPosition(
        suspended_screen_->internal_->output_buffer,
        /*clear=*/true);
    suspended_screen_->dimx_ = 0;
    suspended_screen_->dimy_ = 0;

    // Reset dimensions to force drawing the screen again next time:
    suspended_screen_->internal_->Uninstall();
  }

  // This screen is now active:
  g_active_screen = public_;
  g_active_screen->internal_->Install();

  previous_animation_time_ = animation::Clock::now();
}

void App::Internal::PostMain() {
  // Put cursor position at the end of the drawing.
  TerminalSend(ResetCursorPosition());

  g_active_screen = nullptr;

  // Restore suspended screen.
  if (suspended_screen_) {
    // Clear screen, and put the cursor at the beginning of the drawing.
    public_->ResetPosition(output_buffer, /*clear=*/true);
    public_->dimx_ = 0;
    public_->dimy_ = 0;
    Uninstall();
    std::swap(g_active_screen, suspended_screen_);
    g_active_screen->internal_->Install();
  } else {
    if (use_alternative_screen_ && IsGnuScreenSession()) {
      // Clear the final alternate-screen frame before restoring the primary
      // screen. GNU Screen defaults its `altscreen` setting to off, so it can
      // render the final loading/closing page in the ordinary window even
      // though the child advertised alternate-screen mode. Clearing first
      // removes that fallback frame while preserving primary-screen contents
      // on terminals that implement ?1049 normally.
      TerminalSend("\x1B[2J\x1B[H");
    }
    Uninstall();

    std::cout << "\r";
    // On final exit, keep the current drawing and reset cursor position one
    // line after it.
    if (!use_alternative_screen_) {
      std::cout << "\n";
    }
    std::cout << std::flush;
  }

  int sig = g_last_signal.exchange(0);
  if (sig != 0) {
    RestoreSignalHandlerAndRaise(sig);
  }
}

bool App::Internal::HasQuitted() {
  return quit_;
}

void App::Internal::RunOnce(const Component& component) {
  const AutoReset set_component(&component_, component);
  ExecuteSignalHandlers();
  // POSIX and Emscripten intentionally use small individual reads. Drain
  // several ready chunks so event-level mouse coalescing below can see one
  // complete burst, while bounding each frame so terminal input cannot starve
  // posted tasks or drawing. Win32 applies the same bound to INPUT_RECORDs.
  size_t drained_input = 0;
  while (drained_input < kTerminalInputDrainBudget) {
    const size_t fetched = FetchTerminalEvents(
        kTerminalInputDrainBudget - drained_input);
    if (fetched == 0U) {
      break;
    }
    drained_input += fetched;
  }

  // Any-event mouse tracking can deliver hundreds of adjacent hover samples
  // in one terminal read. Only the final coordinate in a homogeneous moved
  // run can affect the single frame drawn below, so avoid replaying every
  // stale coordinate through an O(list-size) component hit test. Input order
  // is preserved at every key/click/wheel and button/modifier transition.
  std::optional<Event> pending_mouse_move;
  const auto flush_mouse_move = [&] {
    if (pending_mouse_move) {
      public_->Post(std::move(*pending_mouse_move));
      pending_mouse_move.reset();
    }
  };
  while (!quit_ && main_loop_receiver->Has()) {
    auto event = main_loop_receiver->Pop();
    const bool is_mouse_move =
        event.is_mouse() && event.mouse().motion == Mouse::Moved;
    if (!is_mouse_move) {
      flush_mouse_move();
      public_->Post(std::move(event));
      continue;
    }
    if (pending_mouse_move) {
      const auto& previous = pending_mouse_move->mouse();
      const auto& current = event.mouse();
      if (previous.button != current.button ||
          previous.shift != current.shift || previous.meta != current.meta ||
          previous.control != current.control) {
        flush_mouse_move();
      }
    }
    // Reconstruct instead of assigning: Event's generated assignment also
    // carries parser-owned auxiliary state, while this slot represents a new
    // sample and must be replaced in full.
    pending_mouse_move.emplace(std::move(event));
  }
  flush_mouse_move();

  // Execute the pending tasks from the queue.
  const size_t executed_task = task_runner.ExecutedTasks();
  task_runner.RunUntilIdle();
  // If no executed task, we can return early without redrawing the screen.
  if (executed_task == task_runner.ExecutedTasks()) {
    return;
  }

  ExecuteSignalHandlers();
  Draw(component);

  if (selection_data_previous_ != selection_data_) {
    selection_data_previous_ = selection_data_;
    if (selection_on_change_) {
      selection_on_change_();
      public_->Post(Event::Custom);
    }
  }

  // Notify the finalized selection only after a frame that reflects the
  // release has been drawn, so GetSelection() reports the final text.
  // Invalidation is forced because a release alone may leave the frame
  // valid and skip the selection rebuild.
  if (selection_end_pending_) {
    selection_end_pending_ = false;
    if (selection_on_end_) {
      frame_valid_ = false;
      Draw(component);
      selection_on_end_();
      public_->Post(Event::Custom);
    }
  }
}

void App::Private::InjectTerminalEventForTesting(App& app, Event event) {
  app.internal_->event_buffer.Push(std::move(event));
}

size_t App::Private::TerminalInputDrainBudgetForTesting() {
  return kTerminalInputDrainBudget;
}

void App::Internal::RunOnceBlocking(Component component) {
  // Set FPS to 60 at most.
  const auto time_per_frame = std::chrono::microseconds(16666);  // 1s / 60fps

  auto time = std::chrono::steady_clock::now();
  const size_t executed_task = task_runner.ExecutedTasks();

  // Wait for at least one task to execute.
  while (executed_task == task_runner.ExecutedTasks() && !HasQuitted()) {
    RunOnce(component);

    const auto now = std::chrono::steady_clock::now();
    const auto delta = now - time;
    time = now;

    if (delta < time_per_frame) {
      const auto sleep_duration = time_per_frame - delta;
      std::this_thread::sleep_for(sleep_duration);
    }
  }
}

void App::Internal::HandleTask(Component component, Task& task) {
  std::visit(
      [&](auto&& arg) {
        using T = std::decay_t<decltype(arg)>;
        // clang-format off

    // Handle Event.
    if constexpr (std::is_same_v<T, Event>) {

      if (arg.is_cursor_position()) {
        const int probe_reply_index = arg.cursor_y() - 1;
        if (probe_reply_index >= 0 && probe_reply_index < 2 &&
            gnu_screen_width_probe_replies_to_discard_[
                static_cast<std::size_t>(probe_reply_index)] > 0U) {
          --gnu_screen_width_probe_replies_to_discard_[
              static_cast<std::size_t>(probe_reply_index)];
          return;
        }
        cursor_x_ = arg.cursor_x();
        cursor_y_ = arg.cursor_y();
        cursor_position_request.OnReply();
        return;
      }

      if (arg.is_cursor_shape()) {
        cursor_reset_shape_ = arg.cursor_shape();
        return;
      }

      if (arg.IsTerminalCapabilities() || arg.IsTerminalNameVersion() ||
          arg.IsTerminalEmulator()) {
        if (arg.IsTerminalCapabilities()) {
          terminal_capabilities_ = arg.TerminalCapabilities();
        } else if (arg.IsTerminalNameVersion()) {
          terminal_name_ = arg.TerminalName();
          terminal_version_ = arg.TerminalVersion();
        } else {
          terminal_emulator_name_ = arg.TerminalEmulatorName();
          terminal_emulator_version_ = arg.TerminalEmulatorVersion();
        }
        if (defer_terminal_info_) {
          ApplyTerminalInfo(false);
          frame_valid_ = false;
        }
        return;
      }

      if (arg.is_mouse()) {
        arg.mouse().x -= cursor_x_;
        arg.mouse().y -= cursor_y_;
        // A symmetric Screen guard shifts the render origin one physical
        // column right; translate mouse columns back into render coordinates
        // so clicks land on the component they visually hit.
        arg.mouse().x -= gnu_screen_render_origin_x_;
        if (arg.mouse().x < 0) {
          arg.mouse().x = 0;
        }
      }

      arg.screen_ = public_;

      // ScrollSelection only spares the selection of the event during which
      // it is called.
      selection_scrolled_ = false;
      bool handled = component->OnEvent(arg);
      handled = HandleSelection(handled, arg);

      if (arg == Event::CtrlC && (!handled || force_handle_ctrl_c_)) {
        // This is an in-band exit request, not an operating-system SIGINT:
        // a real terminal SIGINT arrives through RecordSignal() and is
        // re-raised after the unwind, while the in-band event must only
        // request the exit so the Loop unwinds without a final reraise.
        g_signal_exit_count++;
      }

#if !defined(_WIN32)
      if (arg == Event::CtrlZ && (!handled || force_handle_ctrl_z_)) {
        RecordSignal(SIGTSTP);
      }
#endif
      
      frame_valid_ = false;
      return;
    }

    // Handle callback
    if constexpr (std::is_same_v<T, Closure>) {
      arg();
      return;
    }

    // Handle Animation
    if constexpr (std::is_same_v<T, AnimationTask>) {
      if (!animation_requested_) {
        return;
      }

      animation_requested_ = false;
      const animation::TimePoint now = animation::Clock::now();
      const animation::Duration delta = now - previous_animation_time_;
      previous_animation_time_ = now;

      animation::Params params(delta);
      component->OnAnimation(params);
      frame_valid_ = false;
      return;
    }
  },
  task);
  // clang-format on
}

bool App::Internal::HandleSelection(bool handled, Event event) {
  if (handled) {
    if (selection_scrolled_) {
      // The handler scrolled the content under the selection and moved its
      // attached anchors along (ScrollSelection), so keep the selection.
      // Content scrolling under a still pointer is a drag motion of its own:
      // re-anchor the end of a drag in progress to the pointer.
      if (selection_pending_ && event.is_mouse()) {
        PlaceSelectionEnd(event.mouse().x, event.mouse().y);
      }
      return true;
    }
    selection_pending_ = nullptr;
    selection_data_.empty = true;
    selection_ = nullptr;
    return true;
  }

  if (!event.is_mouse()) {
    return false;
  }

  auto& mouse = event.mouse();
  if (mouse.button != Mouse::Left) {
    return false;
  }

  if (mouse.motion == Mouse::Pressed) {
    selection_pending_ = public_->CaptureMouse();
    selection_data_.start_x = mouse.x;
    selection_data_.start_y = mouse.y;
    selection_data_.end_x = mouse.x;
    selection_data_.end_y = mouse.y;
    selection_data_.start_attached =
        CurrentSelectionScrollRegion().Contain(mouse.x, mouse.y);
    selection_data_.end_attached = selection_data_.start_attached;
    return false;
  }

  if (!selection_pending_) {
    return false;
  }

  if (mouse.motion == Mouse::Moved) {
    // Consult the auto-scroll handler before refreshing the drag end: the
    // handler may scroll its viewport and shift the anchors, and the end is
    // then re-anchored to the pointer below.
    if (selection_auto_scroll_) {
      selection_auto_scroll_(mouse.x, mouse.y);
    }
    PlaceSelectionEnd(mouse.x, mouse.y);
    return true;
  }

  if (mouse.motion == Mouse::Released) {
    selection_pending_ = nullptr;
    selection_data_.end_x = mouse.x;
    selection_data_.end_y = mouse.y;
    selection_data_.end_attached =
        CurrentSelectionScrollRegion().Contain(mouse.x, mouse.y);
    // A release without any drag is a click: it clears any selection
    // instead of finalizing a zero-width one, which would otherwise
    // select and copy the single glyph under the pointer.
    selection_data_.empty =
        selection_data_.start_x == selection_data_.end_x &&
        selection_data_.start_y == selection_data_.end_y;
    selection_end_pending_ = true;
    return true;
  }

  return false;
}

Box App::Internal::CurrentSelectionScrollRegion() const {
  if (selection_scroll_region_) {
    return *selection_scroll_region_;
  }
  return {0, public_->dimx() - 1, 0, public_->dimy() - 1};
}

void App::Internal::PlaceSelectionEnd(int x, int y) {
  if ((x != selection_data_.end_x) || (y != selection_data_.end_y)) {
    selection_data_.end_x = x;
    selection_data_.end_y = y;
    selection_data_.empty = false;
  }
  selection_data_.end_attached =
      CurrentSelectionScrollRegion().Contain(x, y);
}

std::unique_ptr<Selection> App::Internal::MakeSelection() const {
  const SelectionData& data = selection_data_;
  if (data.empty) {
    return std::make_unique<Selection>();
  }
  // An attached anchor scrolled out of view selects as if it lay on the
  // region's edge, so the nodes drawn around the region stay unselected. The
  // scrolled content (Selection::ScrolledContent) uses the opposite view: it
  // reaches attached anchors wherever they are, and sees anchors placed
  // outside of the region on its edge, keeping content hidden beyond that
  // edge unselected.
  const Box region = CurrentSelectionScrollRegion();
  int start_x = data.start_x;
  int start_y = data.start_y;
  int end_x = data.end_x;
  int end_y = data.end_y;
  int content_start_x = data.start_x;
  int content_start_y = data.start_y;
  int content_end_x = data.end_x;
  int content_end_y = data.end_y;
  if (data.start_attached) {
    ClampSelectionAnchor(region, start_x, start_y);
  } else {
    ClampSelectionAnchor(region, content_start_x, content_start_y);
  }
  if (data.end_attached) {
    ClampSelectionAnchor(region, end_x, end_y);
  } else {
    ClampSelectionAnchor(region, content_end_x, content_end_y);
  }
  return std::make_unique<Selection>(
      start_x, start_y, end_x, end_y,  //
      content_start_x, content_start_y, content_end_x, content_end_y);
}

void App::Internal::Draw(Component component) {
  const bool observe_draw =
      (performance_observer_flags_.load(std::memory_order_acquire) &
       kPerformanceDraw) != 0U;
  if (frame_valid_) {
    if (observe_draw) {
      NotifyDraw(std::chrono::nanoseconds::zero(), false);
    }
    return;
  }
  TerminalFlushDrawScope terminal_flush_draw(*this);
  const auto draw_started =
      observe_draw ? std::chrono::steady_clock::now()
                   : std::chrono::steady_clock::time_point{};
  const auto notify_rendered_draw =
      [this, observe_draw, draw_started] {
        if (!observe_draw) {
          return;
        }
        NotifyDraw(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - draw_started),
            true);
      };
  // Capture is open only around this exact component Render. No performance
  // callback, posted task, later snapshot, or DOM-only render can manufacture
  // a request for it. Exceptions leave a pending state unsealed.
  std::shared_ptr<TerminalFlushState> flush_frame;
  {
    std::scoped_lock lock(terminal_flush_mutex_);
    terminal_flush_frame_.reset();
    terminal_flush_thread_ = std::this_thread::get_id();
    terminal_flush_capture_target_ = &flush_frame;
  }
  Element document;
  try {
    document = component->Render();
  } catch (...) {
    InvalidateTerminalFlush();
    throw;
  }
  {
    std::scoped_lock lock(terminal_flush_mutex_);
    if (terminal_flush_capture_target_ != &flush_frame) {
      // Reentrant drawing/terminal restoration invalidated this Render's
      // capture. Its later output must not leave the nested frame's proof
      // current either. The next ordinary Render can request a fresh source.
      terminal_flush_frame_.reset();
    }
    terminal_flush_capture_target_ = nullptr;
  }
  const bool force_terminal_flush = static_cast<bool>(flush_frame);
  bool terminal_flush_succeeded = false;
  int dimx = 0;
  int dimy = 0;
  auto terminal = Terminal::Size();
  const bool gnu_screen_session =
      dimension_ == AppDimension::Fullscreen &&
      use_alternative_screen_ && IsGnuScreenSession();
  const bool gnu_screen_margin_guard =
      gnu_screen_session && terminal.dimx > 1;
  const bool gnu_screen_left_pad =
      gnu_screen_margin_guard && terminal.dimx > 2;
  document->ComputeRequirement();
  switch (dimension_) {
    case AppDimension::Fixed:
      dimx = public_->dimx_;
      dimy = public_->dimy_;
      break;
    case AppDimension::TerminalOutput:
      dimx = terminal.dimx;
      dimy = util::clamp(document->requirement().min_y, 0, terminal.dimy);
      break;
    case AppDimension::Fullscreen:
      dimx = terminal.dimx;
      dimy = terminal.dimy;
      break;
    case AppDimension::FitComponent:
      dimx = util::clamp(document->requirement().min_x, 0, terminal.dimx);
      dimy = util::clamp(document->requirement().min_y, 0, terminal.dimy);
      break;
  }

  if (gnu_screen_margin_guard) {
    // GNU Screen re-encodes child updates for the outer terminal. For a
    // changed block of rows it writes every physical column followed by CRLF,
    // regardless of the child's absolute CUP updates and DECAWM setting.
    // Terminals that wrap eagerly at the right margin therefore advance twice
    // and leave stale rows behind. Keep one Screen-only guard column so its
    // outer redisplay never reaches that ambiguous margin; tmux and ordinary
    // terminals retain their complete width.
    --dimx;
  }
  if (gnu_screen_left_pad) {
    // Mirror the reserved column on the left so the guarded canvas stays
    // visually centered inside the Screen window instead of hugging the left
    // edge. The render origin shifts one physical column right; the presenter
    // prints a default-styled blank into that cell and offsets the cursor,
    // while input coordinates are translated back via
    // gnu_screen_render_origin_x_.
    --dimx;
  }
  gnu_screen_render_origin_x_ = gnu_screen_left_pad ? 1 : 0;

  const bool resized =
      frame_count_ == 0 || (dimx != public_->dimx_) || (dimy != public_->dimy_);
  const bool use_differential_presenter =
      dimension_ == AppDimension::Fullscreen && use_alternative_screen_;
  if (!use_differential_presenter) {
    // Hide cursor to prevent flickering during the legacy reset/redraw path.
    // The fullscreen presenter owns cursor visibility for its atomic update;
    // hiding it here as well would expose a redundant blink on GNU Screen.
    TerminalSend("\033[?25l");
    TerminalSend(ResetCursorPosition());
  }

  if (frame_count_ != 0) {
    // Reset the cursor position to the lower left corner to start drawing the
    // new frame.
    if (!use_differential_presenter) {
      public_->ResetPosition(output_buffer, resized);
    }

    // If the terminal width decrease, the terminal emulator will start wrapping
    // lines and make the display dirty. We should clear it completely.
    if ((dimx < public_->dimx_) && !use_alternative_screen_) {
      TerminalSend("\033[J");  // clear terminal output
      TerminalSend("\033[H");  // move cursor to home position
    }
  }

  // Resize the screen if needed.
  if (resized) {
    public_->dimx_ = dimx;
    public_->dimy_ = dimy;
    public_->cells_ = std::vector<Cell>(static_cast<size_t>(dimx) *
                                        static_cast<size_t>(dimy));
    Cursor cursor = public_->cursor_;
    cursor.x = dimx - 1;
    cursor.y = dimy - 1;
    public_->SetCursor(cursor);
  }

  // Periodically request the terminal emulator the frame position relative to
  // the screen. This is useful for converting mouse position reported in
  // screen's coordinates to frame's coordinates.
  if (!use_alternative_screen_ && is_stdout_a_tty_) {
    RequestCursorPosition(previous_frame_resized_);
  }
  previous_frame_resized_ = resized;

  selection_ = MakeSelection();
  Render(*public_, document.get(), *selection_);

  if (use_differential_presenter) {
    if (gnu_screen_ambiguous_width_fallback_) {
      // Screen and the outer terminal must agree on every cell before Screen
      // computes its own redisplay. Preserve true full-width text (including
      // CJK), replace EAW=Ambiguous one-cell graphemes, and keep mixed-EAW
      // animation families on one coherent ASCII frame set.
      ApplyAmbiguousWidthFallback(*public_);
    }
    auto current_frame_lines =
        detail::SplitFullscreenRows(public_->ToString());
    const bool frame_unchanged =
        physical_framebuffer_valid_ && !resized &&
        current_frame_lines == previous_frame_lines_;
    const bool cursor_unchanged =
        previous_frame_cursor_valid_ &&
        public_->cursor_.x == previous_frame_cursor_x_ &&
        public_->cursor_.y == previous_frame_cursor_y_ &&
        public_->cursor_.shape == previous_frame_cursor_shape_;
    if (!frame_unchanged || !cursor_unchanged || force_terminal_flush) {
      // Screen and tmux do not reliably implement synchronized output. A
      // full redraw for every mouse or animation event therefore becomes
      // visible line-by-line (and consumes an entire PTY frame). Retain normal
      // differential updates, using absolute full-row recovery only when a
      // multiplexer framebuffer is invalidated or its window changes size.
      auto present_mode = force_terminal_flush
                              ? detail::FullscreenPresentMode::FullRepaint
                              : detail::FullscreenPresentMode::Differential;
      if (!physical_framebuffer_valid_ || resized) {
        present_mode = IsTerminalMultiplexerSession()
                           ? detail::FullscreenPresentMode::FullRepaint
                           : detail::FullscreenPresentMode::FullClear;
      }
      const auto output = detail::PresentFullscreenRows(
          previous_frame_lines_,
          current_frame_lines,
          public_->dimx_,
          public_->dimy_,
          public_->cursor_.x,
          public_->cursor_.y,
          public_->cursor_.shape,
          present_mode,
          gnu_screen_margin_guard,
          gnu_screen_left_pad);
      TerminalSend(output);
      terminal_flush_succeeded = TerminalFlush();
      physical_framebuffer_valid_ = terminal_flush_succeeded;
    }

    previous_frame_lines_ = std::move(current_frame_lines);
    previous_frame_cursor_x_ = public_->cursor_.x;
    previous_frame_cursor_y_ = public_->cursor_.y;
    previous_frame_cursor_shape_ = public_->cursor_.shape;
    previous_frame_cursor_valid_ = true;
    set_cursor_position_.clear();
    if (public_->dimx_ > 0 && public_->dimy_ > 0) {
      // Park inside the guarded canvas: the rightmost render cell sits one
      // physical column further right while the left mirror column is active.
      reset_cursor_position_ = "\x1B[" +
          std::to_string(public_->dimy_) + ";" +
          std::to_string(
              public_->dimx_ + gnu_screen_render_origin_x_) + "H";
    } else {
      reset_cursor_position_.clear();
    }
    public_->Clear();
    frame_valid_ = true;
    frame_count_++;
    notify_rendered_draw();
    terminal_flush_draw.Complete(flush_frame, terminal_flush_succeeded);
    return;
  }

  // Set cursor position for user using tools to insert CJK characters.
  {
    const int dx = public_->dimx_ - 1 - public_->cursor_.x +
                   int(public_->dimx_ != terminal.dimx);
    const int dy = public_->dimy_ - 1 - public_->cursor_.y;

    set_cursor_position_.clear();
    reset_cursor_position_.clear();

    if (dy != 0) {
      set_cursor_position_ += "\x1B[" + std::to_string(dy) + "A";
      reset_cursor_position_ += "\x1B[" + std::to_string(dy) + "B";
    }

    if (dx != 0) {
      set_cursor_position_ += "\x1B[" + std::to_string(dx) + "D";
      reset_cursor_position_ += "\x1B[" + std::to_string(dx) + "C";
    }

    if (public_->cursor_.shape != Screen::Cursor::Hidden) {
      set_cursor_position_ += "\033[?25h";
      set_cursor_position_ +=
          "\033[" + std::to_string(int(public_->cursor_.shape)) + " q";
    }
  }

  public_->ToString(output_buffer);
  TerminalSend(set_cursor_position_);
  terminal_flush_succeeded = TerminalFlush();

  public_->Clear();
  frame_valid_ = true;
  frame_count_++;
  notify_rendered_draw();
  terminal_flush_draw.Complete(flush_frame, terminal_flush_succeeded);
}

std::string App::Internal::ResetCursorPosition() {
  std::string result = std::move(reset_cursor_position_);
  reset_cursor_position_ = "";
  return result;
}

void App::Internal::RequestCursorPosition(bool force) {
  cursor_position_request.Request(force);
}

void App::Internal::TerminalSend(std::string_view s) {
  output_buffer += s;
}

bool App::Internal::TerminalFlush() {
  // Emscripten doesn't implement flush. We interpret zero as flush.
  output_buffer += '\0';
  // Keep the native write AND flush, even when no receipt was requested.
  // Stream state is checked only after those actual operations; it never
  // stands in for an omitted write/flush or for a terminal-emulator ACK.
  std::cout << output_buffer << std::flush;
  const bool succeeded = std::cout.good();
  output_buffer.clear();
  return succeeded;
}

void App::Internal::FlushMouseTrackingDisableAndDrainInput() {
#if !defined(_WIN32) && !defined(__EMSCRIPTEN__)
  if (!is_stdin_a_tty_ || !is_stdout_a_tty_ || tty_fd_ < 0) {
    return;
  }

  // The mouse-reset callbacks have appended their DECRST sequences. Follow
  // them with a cursor-position query: its reply is an ordering fence proving
  // that the terminal processed the mouse resets after emitting every earlier
  // report. Publish this batch without adding the normal NUL flush marker;
  // the final OnExit flush retains the existing wire protocol.
  auto fence_receiver = event_buffer.CreateReceiver();
  TerminalSend(DeviceStatusReport(DSRMode::kCursor));
  std::cout << output_buffer << std::flush;
  output_buffer.clear();

  const auto deadline =
      std::chrono::steady_clock::now() + kMouseExitFenceMaximum;
  bool fence_received = false;
  while (std::chrono::steady_clock::now() < deadline) {
    size_t fetched_input = 0U;
    while (fetched_input < kTerminalInputDrainBudget) {
      const auto fetched = FetchTerminalEvents(
          kTerminalInputDrainBudget - fetched_input);
      if (fetched == 0U) {
        break;
      }
      fetched_input += fetched;
    }
    while (fence_receiver->Has()) {
      if (fence_receiver->Pop().is_cursor_position()) {
        fence_received = true;
      }
    }
    while (main_loop_receiver->Has()) {
      std::ignore = main_loop_receiver->Pop();
    }
    if (fence_received) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
#endif
}

void App::Internal::InstallPipedInputHandling() {
  is_stdin_a_tty_ = false;
  is_stdout_a_tty_ = false;
#if defined(__EMSCRIPTEN__)
  is_stdin_a_tty_ = true;
  is_stdout_a_tty_ = true;
#elif defined(_WIN32)
  is_stdin_a_tty_ = _isatty(_fileno(stdin));
  is_stdout_a_tty_ = _isatty(_fileno(stdout));
#else
  tty_fd_ = STDIN_FILENO;
  is_stdout_a_tty_ = isatty(STDOUT_FILENO);
  // Handle piped input redirection if explicitly enabled by the application.
  // This allows applications to read data from stdin while still receiving
  // keyboard input from the terminal for interactive use.
  if (!handle_piped_input_) {
    is_stdin_a_tty_ = isatty(STDIN_FILENO);
  } else if (isatty(STDIN_FILENO)) {
    is_stdin_a_tty_ = true;
  } else {
    // Open /dev/tty for keyboard input.
    tty_fd_ = open("/dev/tty", O_RDONLY);  // NOLINT
    if (tty_fd_ < 0) {
      // Failed to open /dev/tty (containers, headless systems, etc.)
      tty_fd_ = STDIN_FILENO;  // Fallback to stdin.
      is_stdin_a_tty_ = isatty(STDIN_FILENO);
    } else {
      is_stdin_a_tty_ = true;
      // Close the /dev/tty file descriptor on exit.
      on_exit_functions.emplace([this] {
        close(tty_fd_);
        tty_fd_ = -1;
      });
    }
  }
#endif
}

void App::Internal::InstallTerminalInfo() {
  const bool gnu_screen_session =
      dimension_ == AppDimension::Fullscreen &&
      use_alternative_screen_ && IsGnuScreenSession();
  const char* tmux_session = std::getenv("TMUX");
  const bool gnu_screen_probe_can_enable_unicode =
      tmux_session == nullptr || *tmux_session == '\0';
  // Stay conservative until both Screen and its outer terminal report that
  // U+00B7 occupies one cell. A missing or late reply must never let either
  // side corrupt the retained framebuffer.
  gnu_screen_ambiguous_width_fallback_ =
      gnu_screen_session;

  // Request the terminal to report the current cursor shape. We will restore it
  // on exit.
  if (is_stdout_a_tty_) {
    if (gnu_screen_session) {
      // The setup receiver and main-loop receiver both observe terminal
      // replies. Reserve one row-tagged reply from each probe up front so a
      // reply arriving just after the setup timeout cannot leak into normal
      // CPR state. Counts persist across Install() lifetimes: two delayed
      // generations can otherwise overlap and a one-bit marker would discard
      // only the first.
      ++gnu_screen_width_probe_replies_to_discard_[0];
      ++gnu_screen_width_probe_replies_to_discard_[1];
      // GNU Screen enables double-width handling for East-Asian Ambiguous
      // codepoints in CJK locales independently of the outer terminal. The
      // normal DSR reports Screen's virtual cursor (row 1); a DCS passthrough
      // reports the outer terminal's cursor (row 2). FTXUI lays U+00B7 out as
      // one cell, so only two column-2 replies can safely keep it unchanged.
      // Conceal and erase both probes, then explicitly home both cursor
      // models before the first full repaint.
      TerminalSend(
          "\x1B[?25l"
          "\x1B[1;1H\x1B[8m\xC2\xB7\x1B[0m\x1B[6n"
          "\x1B[1;1H\x1B[2K\x1B[H"
          "\x1BP\x1B[2;1H\x1B[8m\xC2\xB7\x1B[0m\x1B[6n"
          "\x1B[2;1H\x1B[2K\x1B[H\x1B\\");
    }
    TerminalSend(DECRQSS_DECSCUSR);
    TerminalSend("\033[>q");  // XTVERSION
    TerminalSend("\033[>c");  // DA2
    TerminalSend("\033[c");   // DA1
    TerminalFlush();
  }

  // A fullscreen alternate screen has a known origin. Its normal input loop
  // can consume DA, XTVERSION and cursor-shape replies after the first draw.
  // GNU Screen needs both width probes before choosing the first layout.
  defer_terminal_info_ = dimension_ == AppDimension::Fullscreen &&
                         use_alternative_screen_ && !gnu_screen_session &&
                         is_stdin_a_tty_ && is_stdout_a_tty_;
  if (!defer_terminal_info_ && is_stdin_a_tty_ && is_stdout_a_tty_) {
    // A receiver scoped to the setup: keeping one alive after setup would pin
    // every subsequent event in the buffer, growing it for the whole app
    // lifetime.
    auto setup_receiver = event_buffer.CreateReceiver();
    auto start = std::chrono::steady_clock::now();
    bool terminal_capabilities_received = false;
    int gnu_screen_width_probe_column = 0;
    int outer_terminal_width_probe_column = 0;
    bool gnu_screen_width_probe_received =
        !gnu_screen_session;
    // Wait for the cursor shape reply using the setup head.
    while (true) {
      FetchTerminalEvents();
      while (setup_receiver->Has()) {
        const auto event = setup_receiver->Pop();
        if (event.is_cursor_shape()) {
          cursor_reset_shape_ = event.cursor_shape();
        }

        if (gnu_screen_session && event.is_cursor_position() &&
            (event.cursor_y() == 1 || event.cursor_y() == 2)) {
          if (event.cursor_y() == 1) {
            gnu_screen_width_probe_column = event.cursor_x();
          } else {
            outer_terminal_width_probe_column = event.cursor_x();
          }
          if (gnu_screen_width_probe_column != 0 &&
              outer_terminal_width_probe_column != 0) {
            gnu_screen_ambiguous_width_fallback_ =
                !gnu_screen_probe_can_enable_unicode ||
                gnu_screen_width_probe_column != 2 ||
                outer_terminal_width_probe_column != 2;
            gnu_screen_width_probe_received = true;
          }
        }

        if (event.IsTerminalCapabilities()) {
          terminal_capabilities_ = event.TerminalCapabilities();
          terminal_capabilities_received = true;
        }

        if (event.IsTerminalNameVersion()) {
          terminal_name_ = event.TerminalName();
          terminal_version_ = event.TerminalVersion();
        }

        if (event.IsTerminalEmulator()) {
          terminal_emulator_name_ = event.TerminalEmulatorName();
          terminal_emulator_version_ = event.TerminalEmulatorVersion();
        }
      }

      // Response are expected to be received in order, so we can break when
      // the last one (XTVERSION) is received. We also set a timeout to prevent
      // waiting forever in case the terminal doesn't support these queries.
      if (terminal_capabilities_received &&
          gnu_screen_width_probe_received) {
        break;
      }

      if (std::chrono::steady_clock::now() - start >
          std::chrono::milliseconds(500)) {
        break;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
  }

  ApplyTerminalInfo(gnu_screen_session);
}

void App::Internal::ApplyTerminalInfo(bool gnu_screen_session) {
  // Set quirks and color support based on terminal identification.
  Terminal::Quirks quirks = Terminal::GetQuirks();

  auto safe_getenv = [](const char* name) -> std::string_view {
    const char* value = std::getenv(name);
    return value ? value : "";
  };

  auto color_support = Terminal::ComputeColorSupport(
      safe_getenv("TERM"), safe_getenv("COLORTERM"),
      safe_getenv("TERM_PROGRAM"), terminal_name_, terminal_emulator_name_,
      terminal_capabilities_);

  if (gnu_screen_session) {
    // GNU Screen can report the outer emulator's truecolor capability even
    // though its virtual display does not reliably relay 24-bit SGR. Depending
    // on the Screen build, that can produce or leave behind an incorrect bright
    // background. Cap rendering to Screen's advertised palette: dark RGB
    // surfaces become palette index 235 in 256-color mode, or ANSI black in
    // the base-palette mode.
    const auto term = safe_getenv("TERM");
    const auto screen_color_cap =
        term.find("256color") != std::string_view::npos
            ? Terminal::Color::Palette256
            : Terminal::Color::Palette16;
    if (color_support > screen_color_cap) {
      color_support = screen_color_cap;
    }
  }

  quirks.SetColorSupport(color_support);

  const bool is_modern_emulator = (terminal_emulator_name_ != "unknown");
  const bool is_vt220_plus =
      (terminal_name_ != "vt100" && terminal_name_ != "unknown");
  bool reports_utf8 = false;
  for (const int x : terminal_capabilities_) {
    if (x == 52) {
      reports_utf8 = true;
      break;
    }
  }

  // Heuristic: If the terminal emulator is modern, or it reports supporting
  // UTF-8 or color, we can assume it supports block characters and cursor
  // hiding, which are essential for a good experience. This is a heuristic, but
  // it allows us to work around some older terminal emulators that don't
  // support these features, while still providing a good experience on modern
  // terminal emulators that do support these features.
  bool modern = is_modern_emulator || is_vt220_plus || reports_utf8;
  if (modern) {
    quirks.SetBlockCharacters(true);
    quirks.SetCursorHiding(true);
    quirks.SetComponentAscii(false);
  }

  Terminal::SetQuirks(quirks);

  // The cursor-restore exit handler was hoisted into Install() ahead of the
  // mode-enable pushes: the LIFO exit stack must emit it after the DEC and
  // fcode mode resets, not before them.
}

void App::Internal::Signal(int signal) {
  if (signal == SIGABRT) {
    public_->Exit();
    return;
  }

// Windows do no support SIGTSTP / SIGWINCH
#if !defined(_WIN32)
  if (signal == SIGTSTP) {
    public_->Post([&] {
      TerminalSend(ResetCursorPosition());
      public_->ResetPosition(output_buffer, /*clear*/ true);
      Uninstall();
      public_->dimx_ = 0;
      public_->dimy_ = 0;
      (void)std::raise(SIGTSTP);
      Install();
    });
    return;
  }

  if (signal == SIGWINCH) {
    public_->Post(Event::Special({0}));
    return;
  }
#endif
}

size_t App::Internal::FetchTerminalEvents(size_t maximum_input_units) {
  if (maximum_input_units == 0U) {
    return 0U;
  }
#if defined(_WIN32)
  auto get_input_records = [&]() -> std::vector<INPUT_RECORD> {
    // Check if there is input in the console.
    auto console = GetStdHandle(STD_INPUT_HANDLE);
    DWORD number_of_events = 0;
    if (!GetNumberOfConsoleInputEvents(console, &number_of_events)) {
      return std::vector<INPUT_RECORD>();
    }
    if (number_of_events <= 0) {
      // No input, return.
      return std::vector<INPUT_RECORD>();
    }
    // Read the input events.
    const auto bounded_events = std::min<size_t>(
        static_cast<size_t>(number_of_events), maximum_input_units);
    std::vector<INPUT_RECORD> records(bounded_events);
    DWORD number_of_events_read = 0;
    if (!ReadConsoleInput(console, records.data(), (DWORD)records.size(),
                          &number_of_events_read)) {
      return std::vector<INPUT_RECORD>();
    }
    records.resize(number_of_events_read);
    return records;
  };

  auto records = get_input_records();
  if (records.size() == 0) {
    const auto timeout = std::chrono::steady_clock::now() - last_char_time;
    const size_t timeout_microseconds =
        std::chrono::duration_cast<std::chrono::microseconds>(timeout).count();
    terminal_input_parser.Timeout(timeout_microseconds);
    return 0;
  }
  last_char_time = std::chrono::steady_clock::now();

  // Convert the input events to FTXUI events.
  // For each event, we call the terminal input parser to convert it to
  // Event.
  for (const auto& r : records) {
    switch (r.EventType) {
      case KEY_EVENT: {
        auto key_event = r.Event.KeyEvent;
        // ignore UP key events
        if (key_event.bKeyDown == FALSE) {
          continue;
        }
        const wchar_t wc = key_event.uChar.UnicodeChar;
        if (wc == L'\0') {
          // Windows console KEY_EVENT records collapse modifier-only presses
          // into U+0000; only an actual Ctrl+Space maps to CtrlSpace.
          const bool control_pressed =
              (key_event.dwControlKeyState &
               (LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED)) != 0;
          if (key_event.wVirtualKeyCode == VK_SPACE && control_pressed) {
            public_->Post(Event::CtrlSpace);
          }
          continue;
        }
        pending_windows_utf16 += wc;
        if (wc >= 0xd800 && wc <= 0xdbff) {
          // Wait for the Low Surrogate to arrive in the next record.
          continue;
        }
        for (auto it : to_string(pending_windows_utf16)) {
          terminal_input_parser.Add(it);
        }
        pending_windows_utf16.clear();
      } break;
      case WINDOW_BUFFER_SIZE_EVENT:
        public_->Post(Event::Special({0}));
        break;
      case MENU_EVENT:
      case FOCUS_EVENT:
      case MOUSE_EVENT:
        // TODO(mauve): Implement later.
        break;
    }
  }
  return records.size();
#elif defined(__EMSCRIPTEN__)
  // Read chars from the terminal.
  // We configured it to be non blocking.
  std::array<char, 128> out{};
  const auto read_capacity =
      std::min(out.size(), maximum_input_units);
  const ssize_t l = read(STDIN_FILENO, out.data(), read_capacity);
  if (l <= 0) {
    const auto timeout = std::chrono::steady_clock::now() - last_char_time;
    const size_t timeout_microseconds =
        std::chrono::duration_cast<std::chrono::microseconds>(timeout).count();
    terminal_input_parser.Timeout(timeout_microseconds);
    return 0;
  }
  last_char_time = std::chrono::steady_clock::now();

  // Convert the chars to events.
  for (ssize_t i = 0; i < l; ++i) {
    terminal_input_parser.Add(out.at(static_cast<size_t>(i)));
  }
  return (size_t)l;
#else  // POSIX (Linux & Mac)
  struct pollfd pfd = {tty_fd_, POLLIN, 0};
  const int poll_result = poll(&pfd, 1, 0);
  if (poll_result <= 0) {
    const auto timeout = std::chrono::steady_clock::now() - last_char_time;
    const size_t timeout_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(timeout).count();
    terminal_input_parser.Timeout(static_cast<int>(timeout_ms));
    return 0;
  }
  last_char_time = std::chrono::steady_clock::now();

  // Read chars from the terminal.
  std::array<char, 128> out{};
  const auto read_capacity =
      std::min(out.size(), maximum_input_units);
  const ssize_t l = read(tty_fd_, out.data(), read_capacity);
  if (l <= 0) {
    return 0;
  }
  MaybeKeylogRead(out.data(), static_cast<std::size_t>(l));

  // Convert the chars to events.
  for (ssize_t i = 0; i < l; ++i) {
    terminal_input_parser.Add(out.at(static_cast<size_t>(i)));
  }
  return (size_t)l;
#endif
}

void App::Internal::PostAnimationTask() {
  // Frames posted from the delayed chain go through the public post path:
  // they are subject to admission and observable by the post observer.
  public_->Post(AnimationTask());

  // Repeat the animation task every 15ms. This correspond to a frame rate
  // of around 66fps.
  task_runner.PostDelayedTask([this] { PostAnimationTask(); },
                              std::chrono::milliseconds(15));
}

App::App(std::unique_ptr<Internal> internal, int dimx, int dimy)
    : Screen(dimx, dimy), internal_(std::move(internal)) {
  internal_->public_ = this;
}

App::App(App&& other) noexcept : Screen(std::move(other)) {
  internal_ = std::move(other.internal_);
  if (internal_) {
    internal_->InvalidateTerminalFlush();
    internal_->public_ = this;
  }
}

App& App::operator=(App&& other) noexcept {
  Screen::operator=(std::move(other));
  internal_ = std::move(other.internal_);
  if (internal_) {
    internal_->InvalidateTerminalFlush();
    internal_->public_ = this;
  }
  return *this;
}

App::~App() = default;

// static
App App::FixedSize(int dimx, int dimy) {
  auto internal =
      std::make_unique<Internal>(nullptr, AppDimension::Fixed, false);
  return App(std::move(internal), dimx, dimy);
}

// static
App App::Fullscreen() {
  return FullscreenAlternateScreen();
}

// static
App App::FullscreenPrimaryScreen() {
  auto terminal = Terminal::Size();
  auto internal =
      std::make_unique<Internal>(nullptr, AppDimension::Fullscreen, false);
  return App(std::move(internal), terminal.dimx, terminal.dimy);
}

// static
App App::FullscreenAlternateScreen() {
  auto terminal = Terminal::Size();
  auto internal =
      std::make_unique<Internal>(nullptr, AppDimension::Fullscreen, true);
  return App(std::move(internal), terminal.dimx, terminal.dimy);
}

// static
App App::FitComponent() {
  auto terminal = Terminal::Size();
  auto internal =
      std::make_unique<Internal>(nullptr, AppDimension::FitComponent, false);
  return App(std::move(internal), terminal.dimx, terminal.dimy);
}

// static
App App::TerminalOutput() {
  auto terminal = Terminal::Size();
  auto internal =
      std::make_unique<Internal>(nullptr, AppDimension::TerminalOutput, false);
  return App(std::move(internal), terminal.dimx, terminal.dimy);
}

void App::TrackMouse(bool enable) {
  internal_->track_mouse_ = enable;
}

void App::HandlePipedInput(bool enable) {
  internal_->handle_piped_input_ = enable;
}

// static
App* App::Active() {
  return g_active_screen;
}

// static
void App::EmergencyRestoreTerminal() noexcept {
  RestoreTerminalEmergency();
}

void App::Loop(Component component) {
  class Loop loop(this, std::move(component));
  loop.Run();
}

void App::Exit() {
  Post([this] { internal_->ExitNow(); });
}

Closure App::ExitLoopClosure() {
  return [this] { Exit(); };
}

App::TerminalFlushRequest::TerminalFlushRequest(
    std::shared_ptr<TerminalFlushState> state) noexcept
    : state_(std::move(state)) {}

App::TerminalFlushReceipt::TerminalFlushReceipt(
    std::shared_ptr<TerminalFlushState> state) noexcept
    : state_(std::move(state)) {}

std::optional<App::TerminalFlushRequest>
App::RequestTerminalFlushForCurrentDraw() {
  if (!internal_) return std::nullopt;
  std::scoped_lock lock(internal_->terminal_flush_mutex_);
  if (!internal_->terminal_flush_capture_target_ ||
      internal_->terminal_flush_thread_ != std::this_thread::get_id() ||
      internal_->terminal_flush_frame_ || !internal_->installed_ ||
      internal_->quit_) {
    return std::nullopt;
  }
  auto frame = std::make_shared<TerminalFlushState>(this);
  *internal_->terminal_flush_capture_target_ = frame;
  internal_->terminal_flush_frame_ = frame;
  return TerminalFlushRequest(std::move(frame));
}

std::optional<App::TerminalFlushReceipt> App::TakeTerminalFlushReceipt(
    TerminalFlushRequest&& request) noexcept {
  if (!internal_) return std::nullopt;
  std::scoped_lock lock(internal_->terminal_flush_mutex_);
  const auto& frame = request.state_;
  if (!frame || frame != internal_->terminal_flush_frame_ ||
      frame->screen_ != this || !frame->flushed_ || frame->receipt_taken_ ||
      !internal_->installed_ || internal_->quit_ ||
      internal_->terminal_flush_draw_depth_ != 0U ||
      internal_->terminal_flush_thread_ != std::this_thread::get_id()) {
    return std::nullopt;
  }
  frame->receipt_taken_ = true;
  return TerminalFlushReceipt(std::move(request.state_));
}

bool App::ConsumeTerminalFlushReceipt(
    TerminalFlushReceipt&& receipt) noexcept {
  auto frame = std::move(receipt.state_);
  if (!internal_) return false;
  std::scoped_lock lock(internal_->terminal_flush_mutex_);
  if (!frame || frame != internal_->terminal_flush_frame_ ||
      frame->screen_ != this || !frame->flushed_ || !frame->receipt_taken_ ||
      frame->consumed_ || !internal_->installed_ || internal_->quit_ ||
      internal_->terminal_flush_draw_depth_ != 0U ||
      internal_->terminal_flush_thread_ != std::this_thread::get_id()) {
    return false;
  }
  frame->consumed_ = true;
  return true;
}

void App::SetPerformanceObserver(
    ScreenInteractivePerformanceObserver observer) {
  unsigned int flags = 0U;
  if (observer.on_public_post_accepted) {
    flags |= kPerformancePublicPost;
  }
  if (observer.on_draw) {
    flags |= kPerformanceDraw;
  }
  {
    std::scoped_lock lock(internal_->performance_observer_mutex_);
    internal_->performance_observer_ = std::move(observer);
  }
  internal_->performance_observer_flags_.store(
      flags, std::memory_order_release);
}

void App::Internal::NotifyPublicPostAccepted() noexcept {
  if ((performance_observer_flags_.load(std::memory_order_acquire) &
       kPerformancePublicPost) == 0U) {
    return;
  }
  try {
    std::function<void()> callback;
    {
      std::scoped_lock lock(performance_observer_mutex_);
      callback = performance_observer_.on_public_post_accepted;
    }
    if (callback) {
      callback();
    }
  } catch (...) {
    // Performance observation must never affect task admission.
  }
}

void App::Internal::NotifyDraw(std::chrono::nanoseconds elapsed,
                               bool rendered) noexcept {
  try {
    std::function<void(std::chrono::nanoseconds, bool)> callback;
    {
      std::scoped_lock lock(performance_observer_mutex_);
      callback = performance_observer_.on_draw;
    }
    if (callback) {
      callback(elapsed, rendered);
    }
  } catch (...) {
    // Performance observation must never affect rendering or terminal
    // output.
  }
}

bool App::TryPost(Task task) {
  // Tasks sent toward an inactive screen, or one waiting to become inactive,
  // are dropped. Notify only after the queue has accepted the task.
  if (!internal_->installed_.load(std::memory_order_acquire) ||
      internal_->quit_.load(std::memory_order_acquire)) {
    return false;
  }
  internal_->task_runner.PostTask(
      [this, task = std::move(task)]() mutable {
        if (internal_->component_) {
          internal_->HandleTask(internal_->component_, task);
          return;
        }

        // If there is no component, we can still execute closures.
        if (std::holds_alternative<Closure>(task)) {
          std::get<Closure>(task)();
        }
      });
  internal_->NotifyPublicPostAccepted();
  return true;
}

void App::Post(Task task) {
  std::ignore = TryPost(std::move(task));
}

bool App::TryPostEvent(Event event) {
  return TryPost(Task(std::move(event)));
}

void App::PostEvent(Event event) {
  // PostEvent is documented as thread safe: go through the mutex-protected
  // task queue. The event_buffer is only safe to use from the main thread.
  std::ignore = TryPostEvent(std::move(event));
}

// static
void App::PostEventOrExecute(Closure closure) {
  if (!closure) {
    return;
  }
  if (auto* app = App::Active()) {
    app->Post(std::move(closure));
  } else {
    closure();
  }
}

void App::RequestAnimationFrame() {
  if (internal_->animation_requested_) {
    return;
  }
  internal_->animation_requested_ = true;
  auto now = animation::Clock::now();
  const auto time_histeresis = std::chrono::milliseconds(33);
  if (now - internal_->previous_animation_time_ >= time_histeresis) {
    internal_->previous_animation_time_ = now;
  }
}

CapturedMouse App::CaptureMouse() {
  if (internal_->mouse_captured) {
    return nullptr;
  }
  internal_->mouse_captured = true;
  return std::make_unique<CapturedMouseImpl>(
      [this] { internal_->mouse_captured = false; });
}

Closure App::WithRestoredIO(Closure fn) {
  return [this, fn] {
    internal_->Uninstall();
    fn();
    internal_->Install();
  };
}

void App::ForceHandleCtrlC(bool force) {
  internal_->force_handle_ctrl_c_ = force;
}

void App::ForceHandleCtrlZ(bool force) {
  internal_->force_handle_ctrl_z_ = force;
}

std::string App::GetSelection() {
  if (!internal_->selection_) {
    return "";
  }
  return internal_->selection_->GetParts();
}

void App::SelectionChange(std::function<void()> callback) {
  internal_->selection_on_change_ = std::move(callback);
}

void App::SelectionEnd(std::function<void()> callback) {
  internal_->selection_on_end_ = std::move(callback);
}

void App::SelectionAutoScroll(std::function<void(int, int)> handler) {
  internal_->selection_auto_scroll_ = std::move(handler);
}

void App::ShiftSelection(int dx, int dy) {
  auto& data = internal_->selection_data_;
  if (data.empty) {
    return;
  }
  data.start_x += dx;
  data.end_x += dx;
  data.start_y += dy;
  data.end_y += dy;
  internal_->frame_valid_ = false;
}

void App::SelectionScrollRegion(Box region) {
  std::optional<Box> next;
  if (!region.IsEmpty()) {
    next = region;
  }
  if (next != internal_->selection_scroll_region_) {
    internal_->selection_scroll_region_ = next;
    // The region decides where anchors are clamped for the next frame.
    internal_->frame_valid_ = false;
  }
}

void App::ScrollSelection(int dx, int dy) {
  internal_->selection_scrolled_ = true;
  auto& data = internal_->selection_data_;
  // A drag that has not moved yet is still empty, yet its press anchor must
  // follow the content all the same.
  if (data.empty && !internal_->selection_pending_) {
    return;
  }
  if (data.start_attached) {
    data.start_x += dx;
    data.start_y += dy;
  }
  if (data.end_attached) {
    data.end_x += dx;
    data.end_y += dy;
  }
  internal_->frame_valid_ = false;
}

const std::string& App::TerminalName() const {
  return internal_->terminal_name_;
}

int App::TerminalVersion() const {
  return internal_->terminal_version_;
}

const std::string& App::TerminalEmulatorName() const {
  return internal_->terminal_emulator_name_;
}

const std::string& App::TerminalEmulatorVersion() const {
  return internal_->terminal_emulator_version_;
}

const std::vector<int>& App::TerminalCapabilities() const {
  return internal_->terminal_capabilities_;
}

std::vector<std::string> App::TerminalCapabilityNames() const {
  return Event::TerminalCapabilities("", internal_->terminal_capabilities_)
      .TerminalCapabilityNames();
}

// Loop calls these:

void App::ExitNow() {
  internal_->ExitNow();
}
void App::Install() {
  internal_->Install();
}
void App::Uninstall() {
  internal_->Uninstall();
}
void App::PreMain() {
  internal_->PreMain();
}
void App::PostMain() {
  internal_->PostMain();
}
bool App::HasQuitted() {
  return internal_->HasQuitted();
}
void App::RunOnce(const Component& component) {
  internal_->RunOnce(component);
}
void App::RunOnceBlocking(Component component) {
  internal_->RunOnceBlocking(component);
}
void App::HandleTask(Component component, Task& task) {
  internal_->HandleTask(component, task);
}
bool App::HandleSelection(bool handled, Event event) {
  return internal_->HandleSelection(handled, event);
}
void App::Draw(Component component) {
  internal_->Draw(component);
}
std::string App::ResetCursorPosition() {
  return internal_->ResetCursorPosition();
}
void App::RequestCursorPosition(bool force) {
  internal_->RequestCursorPosition(force);
}
void App::TerminalSend(std::string_view s) {
  internal_->TerminalSend(s);
}
void App::TerminalFlush() {
  internal_->TerminalFlush();
}
void App::InstallPipedInputHandling() {
  internal_->InstallPipedInputHandling();
}
void App::InstallTerminalInfo() {
  internal_->InstallTerminalInfo();
}
void App::Signal(int signal) {
  internal_->Signal(signal);
}
size_t App::FetchTerminalEvents() {
  return internal_->FetchTerminalEvents();
}
void App::PostAnimationTask() {
  internal_->PostAnimationTask();
}

Loop::Loop(App* screen, Component component)
    : screen_(screen), component_(std::move(component)) {
  screen_->PreMain();
}

Loop::~Loop() {
  screen_->PostMain();
}

bool Loop::HasQuitted() {
  return screen_->HasQuitted();
}

void Loop::RunOnce() {
  screen_->RunOnce(component_);
}

void Loop::RunOnceBlocking() {
  screen_->RunOnceBlocking(component_);
}

void Loop::Run() {
  while (!HasQuitted()) {
    RunOnceBlocking();
  }
}

}  // namespace ftxui

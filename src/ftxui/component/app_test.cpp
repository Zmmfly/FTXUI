// Copyright 2021 Arthur Sonzogni. All rights reserved.
// Use of this source code is governed by the MIT license that can be found in
// the LICENSE file.
#include <gtest/gtest.h>  // for Test, TestInfo (ptr only), TEST, EXPECT_EQ, Message, TestPartResult
#include <chrono>  // for steady_clock, seconds
#include <csignal>  // for raise, SIGABRT, SIGFPE, SIGILL, SIGINT, SIGSEGV, SIGTERM
#include <ftxui/component/event.hpp>  // for Event, Event::Custom
#include <thread>                     // for thread
#include <tuple>                      // for _Swallow_assign, ignore

#include "ftxui/component/app.hpp"
#include "ftxui/screen/terminal.hpp"
#include "ftxui/component/component.hpp"  // for Renderer
#include "ftxui/component/loop.hpp"
#include "ftxui/dom/elements.hpp"  // for text, Element

#if defined(__unix__)
#include <fcntl.h>
#include <unistd.h>
#include <array>
#include <cstdio>
#include <string>
#endif

#if defined(__linux__)
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <cerrno>
#include <cstdlib>
#endif

namespace ftxui {

namespace {
#if defined(__unix__)

// Capture the standard output (stdout) to a string.
class StdCapture {
 public:
  explicit StdCapture(std::string* captured) : captured_(captured) {
    if (pipe(pipefd_) != 0) {
      return;
    }
    old_stdout_ = dup(fileno(stdout));
    fflush(stdout);
    dup2(pipefd_[1], fileno(stdout));
    close(pipefd_[1]);  // Close the write end in the parent
  }

  ~StdCapture() {
    fflush(stdout);
    dup2(old_stdout_, fileno(stdout));
    close(old_stdout_);

    char buffer[1024];
    ssize_t count;
    while ((count = read(pipefd_[0], buffer, sizeof(buffer))) > 0) {
      captured_->append(buffer, count);
    }

    close(pipefd_[0]);
  }

  StdCapture(const StdCapture&) = delete;
  StdCapture& operator=(const StdCapture&) = delete;

 private:
  int pipefd_[2]{-1, -1};
  int old_stdout_{-1};
  std::string* const captured_;
};

#endif

#if defined(__linux__)
// Exercise raw tty installation and the actual terminal input parser.
class TerminalProbePty {
 public:
  TerminalProbePty() = default;
  ~TerminalProbePty() {
    if (child_ > 0) {
      kill(child_, SIGKILL);
      waitpid(child_, nullptr, 0);
    }
    if (master_ >= 0) close(master_);
  }

  bool Start() {
    master_ = posix_openpt(O_RDWR | O_NOCTTY);
    if (master_ < 0 || grantpt(master_) || unlockpt(master_)) return false;
    const char* slave_name = ptsname(master_);
    if (!slave_name) return false;
    child_ = fork();
    if (child_ != 0) return child_ > 0;
    if (setsid() == -1) _exit(1);
    const int slave = open(slave_name, O_RDWR);
    if (slave < 0) _exit(1);
    winsize size{};
    size.ws_row = 5;
    size.ws_col = 60;
    if (ioctl(slave, TIOCSWINSZ, &size) != 0) _exit(1);
    for (int fd = 0; fd < 3; ++fd) {
      if (dup2(slave, fd) < 0) _exit(1);
    }
    close(slave);
    close(master_);
    setenv("TERM", "vt100", 1);
    for (const char* name : {"STY", "TMUX", "COLORTERM", "TERM_PROGRAM",
                             "WT_SESSION", "NO_COLOR"}) {
      unsetenv(name);
    }
    auto screen = App::Fullscreen();
    std::string typed;
    auto component = Renderer([&] {
      const auto color = Terminal::GetQuirks().ColorSupport();
      return text(std::string(color == Terminal::TrueColor ? "RGB:" : "LOW:") +
                  typed + "!");
    }) | CatchEvent([&](Event event) {
      if (event == Event::Return) {
        screen.Exit();
      } else {
        typed += event.input();
      }
      return true;
    });
    screen.Loop(component);
    _exit(typed == "xy" ? 0 : 2);
  }

  bool WaitFor(const std::string& marker, std::chrono::milliseconds timeout) {
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (output_.find(marker) == std::string::npos) {
      const auto remaining = end - std::chrono::steady_clock::now();
      if (remaining <= decltype(remaining)::zero()) return false;
      pollfd fd{master_, POLLIN, 0};
      const auto wait = std::chrono::ceil<std::chrono::milliseconds>(remaining);
      const int ready = poll(&fd, 1, static_cast<int>(wait.count()));
      if (ready < 0 && errno == EINTR) continue;
      if (ready <= 0) return false;
      char bytes[4096];
      const auto count = read(master_, bytes, sizeof(bytes));
      if (count < 0 && errno == EINTR) continue;
      if (count <= 0) return false;
      output_.append(bytes, static_cast<size_t>(count));
    }
    return true;
  }

  bool Send(const std::string& bytes) const {
    return write(master_, bytes.data(), bytes.size()) == static_cast<ssize_t>(bytes.size());
  }

  bool Finish() {
    if (!Send("\r")) return false;
    int status = 0;
    for (int attempt = 0; attempt < 200; ++attempt) {
      if (waitpid(child_, &status, WNOHANG) == child_) {
        child_ = -1;
        return WIFEXITED(status) && WEXITSTATUS(status) == 0;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
  }

 private:
  int master_ = -1;
  pid_t child_ = -1;
  std::string output_;
};

TEST(App, FullscreenAcceptsInputBeforeTerminalRepliesAndRedrawsOnIdentification) {
  using namespace std::chrono_literals;
  const std::string replies =
      "\x1bP1$r1 q\x1b\\"  // cursor shape
      "\x1b[?62;22c"       // primary device attributes
      "\x1b[>41;360;0c"    // secondary device attributes
      "\x1bP>|kitty(0.39.1)\x1b\\";
  for (const bool immediate : {false, true}) {
    SCOPED_TRACE(immediate);
    TerminalProbePty terminal;
    ASSERT_TRUE(terminal.Start());
    ASSERT_TRUE(terminal.WaitFor("\x1b[c", 3s));
    ASSERT_TRUE(terminal.Send(immediate ? "x" + replies : "x"));
    if (!immediate) {
      ASSERT_TRUE(terminal.WaitFor("LOW:x!", 400ms));
      ASSERT_TRUE(terminal.Send(replies));
    }
    ASSERT_TRUE(terminal.WaitFor("RGB:x!", 2s));
    ASSERT_TRUE(terminal.Send("y"));
    ASSERT_TRUE(terminal.WaitFor("RGB:xy!", 2s));
    ASSERT_TRUE(terminal.Finish());
  }
}

TEST(App, FullscreenAcceptsInputWhenTerminalNeverReplies) {
  using namespace std::chrono_literals;
  TerminalProbePty terminal;
  ASSERT_TRUE(terminal.Start());
  ASSERT_TRUE(terminal.WaitFor("\x1b[c", 3s));
  ASSERT_TRUE(terminal.Send("xy"));
  ASSERT_TRUE(terminal.WaitFor("LOW:xy!", 400ms));
  ASSERT_TRUE(terminal.Finish());
}
#endif

static bool g_test_signal_called = false;
void TestSignalHandler(int) {
  g_test_signal_called = true;
  if (App::Active()) {
    App::Active()->Exit();
  }
}

bool TestSignal(int signal) {
  g_test_signal_called = false;
  auto old_handler = std::signal(signal, TestSignalHandler);

  int called = 0;
  // The tree of components. This defines how to navigate using the keyboard.
  auto component = Renderer([&] {
    called++;
    std::ignore = std::raise(signal);
    called++;
    return text("");
  });

  auto screen = App::FitComponent();
  screen.Loop(component);

  std::signal(signal, old_handler);

  EXPECT_TRUE(g_test_signal_called);
  EXPECT_GE(called, 2);
  return true;
}
}  // namespace

TEST(App, Signal_SIGTERM) {
  TestSignal(SIGTERM);
}
TEST(App, Signal_SIGSEGV) {
  TestSignal(SIGSEGV);
}
TEST(App, Signal_SIGINT) {
  TestSignal(SIGINT);
}
TEST(App, Signal_SIGILL) {
  TestSignal(SIGILL);
}
TEST(App, Signal_SIGABRT) {
  TestSignal(SIGABRT);
}
TEST(App, Signal_SIGFPE) {
  TestSignal(SIGFPE);
}
#if !defined(_WIN32)
TEST(App, Signal_SIGBUS) {
  TestSignal(SIGBUS);
}
TEST(App, Signal_SIGSYS) {
  TestSignal(SIGSYS);
}
TEST(App, Signal_SIGQUIT) {
  TestSignal(SIGQUIT);
}
TEST(App, Signal_SIGHUP) {
  TestSignal(SIGHUP);
}
#endif

// Regression test for:
// https://github.com/ArthurSonzogni/FTXUI/issues/402
TEST(App, PostEventToNonActive) {
  auto screen = App::FitComponent();
  screen.Post(Event::Custom);
}

// Regression test for:
// https://github.com/ArthurSonzogni/FTXUI/issues/402
TEST(App, PostTaskToNonActive) {
  auto screen = App::FitComponent();
  screen.Post([] {});
}

TEST(App, CtrlC) {
  auto old_handler = std::signal(SIGINT, [](int) {});
  auto old_abrt_handler = std::signal(SIGABRT, [](int) {});

  auto screen = App::FitComponent();
  bool called = false;
  auto component = Renderer([&] {
    if (!called) {
      called = true;
      screen.PostEvent(Event::CtrlC);
    }
    return text("");
  });
  screen.Loop(component);

  std::signal(SIGINT, old_handler);
  std::signal(SIGABRT, old_abrt_handler);
}

TEST(App, CtrlC_Forced) {
  auto old_handler = std::signal(SIGINT, [](int) {});
  auto old_abrt_handler = std::signal(SIGABRT, [](int) {});

  auto screen = App::FitComponent();
  screen.ForceHandleCtrlC(true);
  auto component = Renderer([&] {
    screen.PostEvent(Event::CtrlC);
    return text("");
  });

  int ctrl_c_count = 0;
  component |= CatchEvent([&](Event event) {
    if (event != Event::CtrlC) {
      return false;
    }

    ++ctrl_c_count;

    if (ctrl_c_count == 100) {
      return false;
    }

    return true;
  });
  screen.Loop(component);

  ASSERT_LE(ctrl_c_count, 50);

  std::signal(SIGINT, old_handler);
  std::signal(SIGABRT, old_abrt_handler);
}

TEST(App, CtrlC_NotForced) {
  auto old_handler = std::signal(SIGINT, [](int) {});
  auto old_abrt_handler = std::signal(SIGABRT, [](int) {});

  auto screen = App::FitComponent();
  screen.ForceHandleCtrlC(false);
  auto component = Renderer([&] {
    screen.PostEvent(Event::CtrlC);
    return text("");
  });

  int ctrl_c_count = 0;
  component |= CatchEvent([&](Event event) {
    if (event != Event::CtrlC) {
      return false;
    }

    ++ctrl_c_count;

    if (ctrl_c_count == 100) {
      return false;
    }

    return true;
  });
  screen.Loop(component);

  ASSERT_GE(ctrl_c_count, 50);

  std::signal(SIGINT, old_handler);
  std::signal(SIGABRT, old_abrt_handler);
}

// Regression test for:
// https://github.com/ArthurSonzogni/FTXUI/pull/1064/files
TEST(App, FixedSizeInitialFrame) {
#if defined(__unix__)
  std::string output;
  {
    auto capture = StdCapture(&output);

    auto screen = App::FixedSize(2, 2);
    auto component = Renderer([&] { return text("AB"); });

    Loop loop(&screen, component);
    loop.RunOnce();
  }
  using namespace std::string_literals;

  std::string expected;
  // Install the App.
  expected += "\0"s;           // Flush stdout.
  expected += "\x1B[>4;2m"s;   // Enable modifyOtherKeys mode 2.
  expected += "\x1B[>1u"s;     // Push Kitty keyboard disambiguation.
  expected += "\x1B[?2004h"s;  // Enable bracketed-paste mode.
  expected += "\x1B[?7l"s;     // Disable line wrapping.
  expected += "\x1B[?1000h"s;  // Enable mouse tracking.
  expected += "\x1B[?1003h"s;  // Enable mouse motion tracking.
  expected += "\x1B[?1015h"s;  // Enable mouse wheel tracking.
  expected += "\x1B[?1006h"s;  // Enable SGR mouse tracking.
  expected += "\0"s;           // Flush stdout.

  // Reset the screen.
  expected += "\x1B[?25l"s;  // Hide cursor.

  // Print the document.
  expected += "AB\r\n"s;  // Print "AB" and move to the next line.
  expected += "  "s;      // Print two spaces to fill the line.

  // Set cursor position.
  expected += "\x1B[1D"s;  // Move cursor left one character.

  // Flush
  expected += "\0"s;  // Flush stdout.

  // Uninstall the App.
  expected += "\x1B[1C"s;      // Move cursor right one character.
  expected += "\x1B[?1006l"s;  // Disable SGR mouse tracking.
  expected += "\x1B[?1015l"s;  // Disable mouse wheel tracking.
  expected += "\x1B[?1003l"s;  // Disable mouse motion tracking.
  expected += "\x1B[?1000l"s;  // Disable mouse tracking.
  expected += "\x1B[?7h"s;     // Enable line wrapping.
  expected += "\x1B[?2004l"s;  // Disable bracketed-paste mode.
  expected += "\x1B[<u"s;      // Pop Kitty keyboard enhancements.
  expected += "\x1B[>4m"s;     // Reset modifyOtherKeys mode.
  expected += "\x1B[?25h"s;    // Show cursor (restored last on exit).
  expected += "\0"s;           // Flush stdout.

  // Skip one line to avoid the prompt to be printed over the last drawing.
  expected += "\r\n"s;
  ASSERT_EQ(expected, output);
#endif
}

TEST(App, MoveConstructor) {
  auto screen = App::FixedSize(10, 10);
  App screen2 = std::move(screen);

  int called = 0;
  auto component = Renderer([&] {
    called++;
    return text("Hello");
  });

  Loop loop(&screen2, component);
  loop.RunOnce();
  EXPECT_EQ(called, 1);
}

// PostEvent is documented as thread safe. Posting from another thread while
// the main loop runs must deliver every event, without data races.
TEST(App, PostEventFromAnotherThread) {
  int received = 0;
  auto component =
      CatchEvent(Renderer([] { return text(""); }), [&](const Event& event) {
        if (event == Event::Custom) {
          received++;
        }
        return true;
      });
  auto screen = App::FixedSize(10, 1);
  Loop loop(&screen, component);

  constexpr int kCount = 10000;
  std::thread poster([&] {
    for (int i = 0; i < kCount; ++i) {
      screen.PostEvent(Event::Custom);
    }
  });

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (received < kCount && std::chrono::steady_clock::now() < deadline) {
    loop.RunOnce();
  }
  poster.join();
  EXPECT_EQ(received, kCount);
}

TEST(App, MoveAssignment) {
  auto screen = App::FixedSize(10, 10);
  auto screen2 = App::FixedSize(5, 5);
  screen2 = std::move(screen);

  int called = 0;
  auto component = Renderer([&] {
    called++;
    return text("Hello");
  });

  Loop loop(&screen2, component);
  loop.RunOnce();
  EXPECT_EQ(called, 1);
}

}  // namespace ftxui

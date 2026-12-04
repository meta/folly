/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// This is heavily inspired by the signal handler from google-glog

#include <folly/debugging/symbolizer/SignalHandler.h>

#include <signal.h>

#include <atomic>
#include <cerrno>
#include <ctime>
#include <mutex>
#include <vector>

#include <glog/logging.h>

#include <folly/Portability.h>
#include <folly/ScopeGuard.h>
#include <folly/debugging/symbolizer/ElfCache.h>
#include <folly/debugging/symbolizer/Symbolizer.h>
#include <folly/lang/ToAscii.h>
#include <folly/portability/SysSyscall.h>
#include <folly/portability/Unistd.h>

namespace folly {
namespace symbolizer {

#ifdef _WIN32

const unsigned long kAllFatalSignals = ~0UL;

#else

const unsigned long kAllFatalSignals = (1UL << SIGSEGV) | (1UL << SIGILL) |
    (1UL << SIGFPE) | (1UL << SIGABRT) | (1UL << SIGBUS) | (1UL << SIGTERM) |
    (1UL << SIGQUIT);

#endif

#ifndef SI_KERNEL
#define SI_KERNEL 0x80
#endif
#ifndef SI_TKILL
#define SI_TKILL (-6)
#endif

namespace {

/**
 * Fatal signal handler registry.
 */
class FatalSignalCallbackRegistry {
 public:
  FatalSignalCallbackRegistry();

  void add(SignalCallback func);
  void markInstalled();
  void run();

 private:
  std::atomic<bool> installed_;
  std::mutex mutex_;
  std::vector<SignalCallback> handlers_;
};

FatalSignalCallbackRegistry::FatalSignalCallbackRegistry()
    : installed_(false) {}

void FatalSignalCallbackRegistry::add(SignalCallback func) {
  std::lock_guard lock(mutex_);
  CHECK(!installed_) << "FatalSignalCallbackRegistry::add may not be used "
                        "after installing the signal handlers.";
  handlers_.push_back(func);
}

void FatalSignalCallbackRegistry::markInstalled() {
  std::lock_guard lock(mutex_);
  CHECK(!installed_.exchange(true))
      << "FatalSignalCallbackRegistry::markInstalled must be called "
      << "at most once";
}

void FatalSignalCallbackRegistry::run() {
  if (!installed_) {
    return;
  }

  for (auto& fn : handlers_) {
    fn();
  }
}

std::atomic<FatalSignalCallbackRegistry*> gFatalSignalCallbackRegistry{};

FatalSignalCallbackRegistry* getFatalSignalCallbackRegistry() {
  // Leak it so we don't have to worry about destruction order
  static FatalSignalCallbackRegistry* fatalSignalCallbackRegistry =
      new FatalSignalCallbackRegistry();

  return fatalSignalCallbackRegistry;
}

// Plain global for async-signal-safe access from the signal handler.
// NOLINTNEXTLINE(facebook-avoid-non-const-global-variables)
std::atomic<bool> gFatalSignalReceived{false};

} // namespace

void addFatalSignalCallback(SignalCallback cb) {
  getFatalSignalCallbackRegistry()->add(cb);
}

void installFatalSignalCallbacks() {
  getFatalSignalCallbackRegistry()->markInstalled();
}

namespace detail {

// Plain globals (not function-local statics) so they stay async-signal-safe to
// touch from a signal handler.
// NOLINTNEXTLINE(facebook-avoid-non-const-global-variables)
std::atomic<uintptr_t> gFatalSignalThread{0};
// NOLINTNEXTLINE(facebook-avoid-non-const-global-variables)
std::atomic<bool> gInRecursiveFatalSignalHandler{false};

uintptr_t tryClaimFatalSignalThread(uintptr_t threadId) {
  uintptr_t expected = 0;
  gFatalSignalThread.compare_exchange_strong(expected, threadId);
  return expected;
}

void releaseFatalSignalThread() {
  gFatalSignalThread.store(0);
}

void setFatalSignalReceived(bool received) {
  gFatalSignalReceived.store(received, std::memory_order_relaxed);
}

} // namespace detail

#ifdef _WIN32

namespace detail {

void invokeFatalSignalCallbacks() {
  if (auto* reg =
          gFatalSignalCallbackRegistry.load(std::memory_order_acquire)) {
    reg->run();
  }
}

} // namespace detail

#endif // _WIN32

#ifndef _WIN32

namespace {

struct FatalSignalInfo {
  int number;
  const char* name;
  struct sigaction oldAction;
};

FatalSignalInfo kFatalSignals[] = {
    {SIGSEGV, "SIGSEGV", {}},
    {SIGILL, "SIGILL", {}},
    {SIGFPE, "SIGFPE", {}},
    {SIGABRT, "SIGABRT", {}},
    {SIGBUS, "SIGBUS", {}},
    {SIGTERM, "SIGTERM", {}},
    {SIGQUIT, "SIGQUIT", {}},
    {0, nullptr, {}},
};

template <typename...>
bool try_async_reraise(int signum, siginfo_t* info) {
  using folly::detail::linux_syscall;
#if defined(__linux__) && defined(SYS_pidfd_send_signal) && \
    defined(SYS_pidfd_open)
  constexpr long nr_pidfd_send_signal = SYS_pidfd_send_signal;
  constexpr long nr_pidfd_open = SYS_pidfd_open;
#else
  constexpr long nr_pidfd_send_signal = -1;
  constexpr long nr_pidfd_open = -1;
#endif
  if constexpr (kIsLinux && nr_pidfd_send_signal >= 0 && nr_pidfd_open >= 0) {
    // We could use PIDFD_SELF since linux-6.15 (released 2025-05-25), but that
    // causes memory leaks on some kernels (see
    // https://git.kernel.org/pub/scm/linux/kernel/git/torvalds/linux.git/commit/?id=a2c1f82618b0b65f1ef615aa9cfdac8122537d69).
    auto const tid = linux_syscall(FOLLY_SYS_gettid);
    // pidfd_open introduced in linux-5.3 (released 2019-09-15)
    int const fd = to_narrow(linux_syscall(nr_pidfd_open, tid, 0));
    if (-1 == fd) {
      return false;
    }
    // pidfd_send_signal introduced in linux-5.1 (released 2019-05-05)
    // no need to close(fd) after this - the process is about to terminate
    return 0 == linux_syscall(nr_pidfd_send_signal, fd, signum, info, 0);
  }
  return false;
}

void signalHandler(int signum, siginfo_t* info, void* uctx);

[[maybe_unused]] void callPreviousSignalHandler(int signum, siginfo_t* info) {
  // Restore disposition to old disposition, then kill ourselves with the same
  // signal. The signal will remain blocked until the current call to the signal
  // handler returns.
  //
  // On Linux, use pidfd_send_signal to re-raise the original signal with the
  // original siginfo structure. Otherwise, just re-raise the original signal.
  // Re-raising the original signal with the original siginfo enables the Linux
  // kernel to record the true cause of the signal into the coredump. Otherwise,
  // the kernel would see the explicit call to raise() as the cause and would
  // record that in the coredump.
  //
  // For a signal arising from a faulting instruction, there is an alternative
  // technique. After restoring disposition, the signal handler would simply
  // return. Then the faulting instruction would execute again and be expected
  // to trigger the same signal again. The second time, there would be no signal
  // handler to handle the signal, so the kernel would see this second execution
  // of the instruction as the true cause of the signal and would record that in
  // the coredump. However, this technique is subject to the race where another
  // thread might resolve the fault, causing the instruction's second execution
  // to resume without fault. This can be a problem since we do want the process
  // to terminate immediately with a coredump, and since the process resumes but
  // without the corresponding signal handler anymore so the next time the same
  // fault type happens there is no signal handler to report it.
  for (auto p = kFatalSignals; p->name; ++p) {
    if (p->number == signum) {
      sigaction(signum, &p->oldAction, nullptr);
      if (try_async_reraise(signum, info)) {
        return;
      }
      // Unblock the signal before raising it. Since our handler doesn't use
      // SA_NODEFER, the signal is currently blocked.
      sigset_t mask;
      sigemptyset(&mask);
      sigaddset(&mask, signum);
      pthread_sigmask(SIG_UNBLOCK, &mask, nullptr);
      raise(signum);
    }
  }

  // Not one of the signals we know about. Oh well. Reset to default.
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = SIG_DFL;
  sigaction(signum, &sa, nullptr);
  if (try_async_reraise(signum, info)) {
    return;
  }
  raise(signum);
}

#if defined(FOLLY_USE_SYMBOLIZER) && FOLLY_USE_SYMBOLIZER

// Note: not thread-safe, but that's okay, as we only let one thread
// in our signal handler at a time.
//
// Leak it so we don't have to worry about destruction order
//
// Initialized by installFatalSignalHandler
SafeStackTracePrinter* gStackTracePrinter;

void print(StringPiece sp) {
  gStackTracePrinter->print(sp);
}

void flush() {
  gStackTracePrinter->flush();
}

void printDec(uint64_t val) {
  char buf[to_ascii_size_max_decimal<uint64_t>];
  size_t n = to_ascii_decimal(buf, val);
  gStackTracePrinter->print(StringPiece(buf, n));
}

void printHex(uint64_t val) {
  char buf[2 + to_ascii_size_max<16, uint64_t>];
  auto out = buf + 0;
  *out++ = '0';
  *out++ = 'x';
  out += to_ascii_lower<16>(out, buf + sizeof(buf), val);
  gStackTracePrinter->print(StringPiece(buf, out - buf));
}

void dumpTimeInfo() {
  SCOPE_EXIT {
    flush();
  };
  time_t now = time(nullptr);
  print("*** Aborted at ");
  printDec(now);
  print(" (Unix time, try 'date -d @");
  printDec(now);
  print("') ***\n");
}

// Any signal can have a generic SI_CODE attached to it.
const char* generic_sicode_reason(int si_code) {
  switch (si_code) {
    case SI_USER:
      return "sent by kill, sigsend or raise";
    case SI_QUEUE:
      return "sent by sigqueue";
    case SI_TIMER:
      return "sent by alarm/timer expiry";
    case SI_ASYNCIO:
      return "sent by AIO completion";
    case SI_KERNEL:
      return "sent by kernel (SI_KERNEL)";
    case SI_TKILL:
      return "sent by tkill or tgkill";
    default:
      return nullptr;
  }
}

const char* sigill_reason(int si_code) {
  switch (si_code) {
    case ILL_ILLOPC:
      return "illegal opcode";
    case ILL_ILLOPN:
      return "illegal operand";
    case ILL_ILLADR:
      return "illegal addressing mode";
    case ILL_ILLTRP:
      return "illegal trap";
    case ILL_PRVOPC:
      return "privileged opcode";
    case ILL_PRVREG:
      return "privileged register";
    case ILL_COPROC:
      return "coprocessor error";
    case ILL_BADSTK:
      return "internal stack error";

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigfpe_reason(int si_code) {
  switch (si_code) {
    case FPE_INTDIV:
      return "integer divide by zero";
    case FPE_INTOVF:
      return "integer overflow";
    case FPE_FLTDIV:
      return "floating-point divide by zero";
    case FPE_FLTOVF:
      return "floating-point overflow";
    case FPE_FLTUND:
      return "floating-point underflow";
    case FPE_FLTRES:
      return "floating-point inexact result";
    case FPE_FLTINV:
      return "floating-point invalid operation";
    case FPE_FLTSUB:
      return "subscript out of range";

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigsegv_reason(int si_code) {
  switch (si_code) {
    case SEGV_MAPERR:
      return "address not mapped to object";
    case SEGV_ACCERR:
      return "invalid permissions for mapped object";

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigbus_reason(int si_code) {
  switch (si_code) {
    case BUS_ADRALN:
      return "invalid address alignment";
    case BUS_ADRERR:
      return "nonexistent physical address";
    case BUS_OBJERR:
      return "object-specific hardware error";
#ifdef BUS_MCEERR_AR
    case BUS_MCEERR_AR:
      return "hardware memory error: action required";
#endif
#ifdef BUS_MCEERR_AO
    case BUS_MCEERR_AO:
      return "hardware memory error: action optional";
#endif

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigtrap_reason(int si_code) {
  switch (si_code) {
    case TRAP_BRKPT:
      return "process breakpoint";
    case TRAP_TRACE:
      return "process trace trap";

      // TRAP_BRANCH and TRAP_HWBKPT: in sigaction(2) but not in headers.

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigchld_reason(int si_code) {
  switch (si_code) {
    case CLD_EXITED:
      return "child has exited";
    case CLD_KILLED:
      return "child was killed";
    case CLD_DUMPED:
      return "child terminated abnormally";
    case CLD_TRAPPED:
      return "traced child has trapped";
    case CLD_STOPPED:
      return "child has stopped";
    case CLD_CONTINUED:
      return "stopped child has continued";

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* sigio_reason(int si_code) {
  switch (si_code) {
    case POLL_IN:
      return "data input available";
    case POLL_OUT:
      return "output buffers available";
    case POLL_MSG:
      return "input message available";
    case POLL_ERR:
      return "I/O error";
    case POLL_PRI:
      return "high priority input available";
    case POLL_HUP:
      return "device disconnected";

    default:
      return generic_sicode_reason(si_code);
  }
}

const char* signal_reason(int signum, int si_code) {
  switch (signum) {
    case SIGILL:
      return sigill_reason(si_code);
    case SIGFPE:
      return sigfpe_reason(si_code);
    case SIGSEGV:
      return sigsegv_reason(si_code);
    case SIGBUS:
      return sigbus_reason(si_code);
    case SIGTRAP:
      return sigtrap_reason(si_code);
    case SIGCHLD:
      return sigchld_reason(si_code);
    case SIGIO:
      return sigio_reason(si_code); // aka SIGPOLL
    default:
      return generic_sicode_reason(si_code);
  }
}

void dumpSignalInfo(int signum, siginfo_t* siginfo) {
  SCOPE_EXIT {
    flush();
  };
  // Get the signal name, if possible.
  const char* name = nullptr;
  for (auto p = kFatalSignals; p->name; ++p) {
    if (p->number == signum) {
      name = p->name;
      break;
    }
  }

  print("*** Signal ");
  printDec(signum);
  if (name) {
    print(" (");
    print(name);
    print(")");
  }

  print(" (");
  printHex(reinterpret_cast<uint64_t>(siginfo->si_addr));
  print(") received by PID ");
  printDec(getpid());
  print(" (pthread TID ");
  printHex((uint64_t)pthread_self());
#if defined(__linux__)
  print(") (linux TID ");
  printDec(syscall(__NR_gettid));
#elif defined(__FreeBSD__)
  long tid = 0;
  syscall(432, &tid);
  print(") (freebsd TID ");
  printDec(tid);
#endif

  // Kernel-sourced signals don't give us useful info for pid/uid.
  if (siginfo->si_code <= 0) {
    print(") (maybe from PID ");
    printDec(siginfo->si_pid);
    print(", UID ");
    printDec(siginfo->si_uid);
  }

  auto reason = signal_reason(signum, siginfo->si_code);

  print(") (code: ");
  // If we can't find a reason code make a best effort to print the (int) code.
  if (reason != nullptr) {
    print(reason);
  } else {
    if (siginfo->si_code < 0) {
      print("-");
      printDec(-siginfo->si_code);
    } else {
      printDec(siginfo->si_code);
    }
  }

  print("), stack trace: ***\n");
}

} // namespace

namespace detail {

uintptr_t currentFatalSignalThreadId() {
  pthread_t t = pthread_self();
  static_assert(
      sizeof(t) <= sizeof(uintptr_t), "pthread_t larger than uintptr_t");
  uintptr_t out = 0;
  std::memcpy(&out, &t, sizeof(t));
  return out;
}

} // namespace detail

namespace {

// Here be dragons.
void innerSignalHandler(int signum, siginfo_t* info, void* /* uctx */) {
  // First, let's only let one thread in here at a time.
  const uintptr_t threadId = detail::currentFatalSignalThreadId();

  for (;;) {
    const uintptr_t holder = detail::tryClaimFatalSignalThread(threadId);
    if (holder == 0) {
      break;
    }
    if (holder == threadId) {
      // First time here. Try to dump the stack trace without symbolization.
      // If we still fail, well, we're mightily screwed, so we do nothing the
      // next time around.
      if (!detail::gInRecursiveFatalSignalHandler.exchange(true)) {
        print("Entered fatal signal handler recursively. We're in trouble.\n");
        gStackTracePrinter->printStackTrace(false); // no symbolization
      }
      return;
    }

    // Wait a while, try again.
    timespec ts;
    ts.tv_sec = 0;
    ts.tv_nsec = 100L * 1000 * 1000; // 100ms
    nanosleep(&ts, nullptr);
  }

  dumpTimeInfo();
  dumpSignalInfo(signum, info);
  gStackTracePrinter->printStackTrace(true); // with symbolization

  // Run user callbacks
  auto callbacks = gFatalSignalCallbackRegistry.load(std::memory_order_acquire);
  if (callbacks) {
    callbacks->run();
  }
}

void signalHandler(int signum, siginfo_t* info, void* uctx) {
  detail::setFatalSignalReceived(true);

  int savedErrno = errno;
  SCOPE_EXIT {
    flush();
    errno = savedErrno;
  };
  innerSignalHandler(signum, info, uctx);

  detail::releaseFatalSignalThread();
  // Kill ourselves with the previous handler.
  callPreviousSignalHandler(signum, info);
}

#endif // FOLLY_USE_SYMBOLIZER

// Small sigaltstack size threshold.
// 51392 is known to cause the signal handler to stack overflow during
// symbolization of trivial async stacks (e.g [] { CHECK(false); co_return; }).
// 54016 is known to cause the signal handler to stack overflow during
// symbolization of less trivial async stacks. Setting 64KB to have a bit larger
// and "less" magical threshold.
[[maybe_unused]] constexpr size_t kSmallSigAltStackSize = 65536;

[[maybe_unused]] bool isSmallSigAltStackEnabled() {
#if FOLLY_APPLE_TVOS
  // sigaltstack is banned on tvOS
  return false;
#else
  stack_t ss;
  if (sigaltstack(nullptr, &ss) != 0) {
    return false;
  }
  if ((ss.ss_flags & SS_DISABLE) != 0) {
    return false;
  }
  return ss.ss_size <= kSmallSigAltStackSize;
#endif
}

} // namespace

#endif // _WIN32

namespace {
std::atomic<bool> gAlreadyInstalled;
}

void installFatalSignalHandler(std::bitset<64> signals) {
#ifdef _WIN32
  if (signals.none()) {
    return;
  }
#endif
  if (gAlreadyInstalled.exchange(true)) {
    // Already done.
    return;
  }

  // make sure gFatalSignalCallbackRegistry is created before we
  // install the fatal signal handler
  gFatalSignalCallbackRegistry.store(
      getFatalSignalCallbackRegistry(), std::memory_order_release);

#ifdef _WIN32
  detail::installFatalSignalHandlerWindows();
#elif defined(FOLLY_USE_SYMBOLIZER) && FOLLY_USE_SYMBOLIZER
  // If a small sigaltstack is enabled (ex. Rust stdlib might use sigaltstack
  // to set a small stack), the default SafeStackTracePrinter would likely
  // stack overflow. Replace it with the unsafe self-allocate printer.
  bool useUnsafePrinter = kIsLinux && isSmallSigAltStackEnabled();
  if (useUnsafePrinter) {
#if FOLLY_HAVE_ELF
    SignalSafeElfCache::warmUp();
#endif
#if FOLLY_HAVE_SWAPCONTEXT
    gStackTracePrinter = new UnsafeSelfAllocateStackTracePrinter();
#else
    // This environment does not support swapcontext, so always use
    // SafeStackTracePrinter.
    gStackTracePrinter = new SafeStackTracePrinter();
#endif // FOLLY_HAVE_SWAPCONTEXT
  } else {
    gStackTracePrinter = new SafeStackTracePrinter();
  }

  struct sigaction sa{};
  memset(&sa, 0, sizeof(sa));
  if (useUnsafePrinter) {
    // The signal handler is not async-signal-safe. Block all signals to
    // make it safer. But it's still unsafe.
    sigfillset(&sa.sa_mask);
  } else {
    sigemptyset(&sa.sa_mask);
  }
  // By default signal handlers are run on the signaled thread's stack.
  // In case of stack overflow running the SIGSEGV signal handler on
  // the same stack leads to another SIGSEGV and crashes the program.
  // Use SA_ONSTACK, so alternate stack is used (only if configured via
  // sigaltstack).
  // Golang also requires SA_ONSTACK. See:
  // https://golang.org/pkg/os/signal/#hdr-Go_programs_that_use_cgo_or_SWIG
  sa.sa_flags |= SA_SIGINFO | SA_ONSTACK;
  sa.sa_sigaction = &signalHandler;

  for (auto p = kFatalSignals; p->name; ++p) {
    if ((p->number < static_cast<int>(signals.size())) &&
        signals.test(p->number)) {
      CHECK_ERR(sigaction(p->number, &sa, &p->oldAction));
    }
  }
#endif // FOLLY_USE_SYMBOLIZER
}

bool fatalSignalReceived() {
  return gFatalSignalReceived.load(std::memory_order_relaxed);
}

bool setFatalSignalOutputSink(SignalOutputSink sink) {
#if !defined(_WIN32) && defined(FOLLY_USE_SYMBOLIZER) && FOLLY_USE_SYMBOLIZER
  return gStackTracePrinter && gStackTracePrinter->setOutputSink(sink);
#else
  (void)sink;
  return false;
#endif
}

} // namespace symbolizer
} // namespace folly

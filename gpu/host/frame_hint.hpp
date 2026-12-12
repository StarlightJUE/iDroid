// SPDX-License-Identifier: GPL-3.0-or-later

// The host's part of each frame, timed against the panel's refresh for Android's performance
// hints (APerformanceHint, API 33).
//
// A frame of the compositor's crosses this process in stages: its command buffers, which the
// library takes from the guest, turns into Vulkan work and submits; their completion, which
// the guest's swap waits for; and the swap's present, whose surface the window draws. Each stage
// is short, and each runs on a thread of this process that wakes for it, on a CPU the kernel's
// governor keeps slow while each thread's load looks light. The compositor draws into two
// surfaces, and starts a frame only once the frame two before is off its surface: where the
// stages add up to more than a refresh, the next frame starts a refresh late.
//
// So this process keeps one hint session of its threads, the way a game's renderer does, and
// reports for each present the window drew how long the frame took from the compositor's swap
// (ikernel's SwapEnd) to the window's picture of it, with the panel's refresh period as the
// target. Android raises the session's threads' clamps while frames take longer and lowers
// them as frames fit; with no frames nothing is reported, and the boost lapses. A Pixel 11 Pro
// (PowerVR CXTP-48-1536) dragging its Home Screen at 120 Hz showed 83 to 93 frames a second
// with no session (--no-frame-hint) and 100 to 109 with one over this process's threads
// (**measured** 2026-12-11, docs/gpu/powervr.md); one over a single stage's threads did little,
// one of no thread of this process's (the GPU's headroom alone) nothing, and one over the
// compositor's threads in the guest no more than this one.
//
// The session's threads are this process's, all of them: each guest process's work runs on
// threads of its own, which come and go with it. They are read again at most once a second,
// as frames are reported, and a changed set replaces the session's (setThreads, API 34; before
// it a new session). Where the device has no hint service (before API 33, or a manager or
// session refused) nothing is reported, and the host runs as it would without.
#pragma once
#include <dirent.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/types.h>
#include <time.h>

#include <algorithm>
#include <mutex>
#include <vector>

class FrameHint {
 public:
  // `say` writes a line of the host's log.
  explicit FrameHint(void (*say)(const char* fmt, ...)) : say_(say) {}

  // A frame the window drew, `actual_ns` after the compositor's swap, against a refresh of
  // `period_ns`. Nothing for a time of none, or a frame that took a second or more (a guest
  // that stood still, not a frame).
  void report(int64_t actual_ns, int64_t period_ns) {
    if (actual_ns <= 0 || period_ns <= 0 || actual_ns >= kSecondNs) return;
    std::lock_guard<std::mutex> hold(lock_);
    if (!load()) return;
    const int64_t now = now_ns();
    if (now - threads_at_ >= kSecondNs) update_threads(now);
    if (!session_) return;
    if (period_ns != target_ns_ && update_target_(session_, period_ns) == 0) target_ns_ = period_ns;
    report_(session_, actual_ns);
    note(now, actual_ns);
  }

 private:
  using GetManager = void* (*)();
  using CreateSession = void* (*)(void* manager, const int32_t* tids, size_t size, int64_t target_ns);
  using UpdateTarget = int (*)(void* session, int64_t target_ns);
  using ReportActual = int (*)(void* session, int64_t actual_ns);
  using CloseSession = void (*)(void* session);
  using SetThreads = int (*)(void* session, const pid_t* tids, size_t size);

  static constexpr int64_t kSecondNs = 1000000000;
  static constexpr size_t kTimes = 256;  // the frames of a second the summary's median is of

  static int64_t now_ns() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<int64_t>(ts.tv_sec) * kSecondNs + ts.tv_nsec;
  }

  // Whether the hint service's functions and manager are here: looked up once.
  bool load() {
    if (loaded_) return manager_ != nullptr;
    loaded_ = true;
    void* lib = dlopen("libandroid.so", RTLD_NOW);
    if (!lib) return false;
    auto get_manager = reinterpret_cast<GetManager>(dlsym(lib, "APerformanceHint_getManager"));
    create_ = reinterpret_cast<CreateSession>(dlsym(lib, "APerformanceHint_createSession"));
    update_target_ = reinterpret_cast<UpdateTarget>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
    report_ = reinterpret_cast<ReportActual>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
    close_ = reinterpret_cast<CloseSession>(dlsym(lib, "APerformanceHint_closeSession"));
    set_threads_ = reinterpret_cast<SetThreads>(dlsym(lib, "APerformanceHint_setThreads"));
    if (!get_manager || !create_ || !update_target_ || !report_ || !close_) {
      say_("the frame hint: this Android has no performance hints");
      return false;
    }
    manager_ = get_manager();
    if (!manager_) say_("the frame hint: no performance hint manager");
    return manager_ != nullptr;
  }

  // This process's threads, in order.
  static std::vector<int32_t> threads() {
    std::vector<int32_t> tids;
    DIR* dir = opendir("/proc/self/task");
    if (!dir) return tids;
    while (dirent* e = readdir(dir))
      if (e->d_name[0] >= '0' && e->d_name[0] <= '9') tids.push_back(atoi(e->d_name));
    closedir(dir);
    std::sort(tids.begin(), tids.end());
    return tids;
  }

  // The session of this process's threads as they are now, made or changed where they differ
  // from its own.
  void update_threads(int64_t now) {
    threads_at_ = now;
    std::vector<int32_t> tids = threads();
    if (tids.empty() || tids == tids_) return;
    if (session_ && set_threads_ && set_threads_(session_, tids.data(), tids.size()) == 0) {
      tids_ = std::move(tids);
      return;
    }
    if (session_) close_(session_);
    session_ = create_(manager_, tids.data(), tids.size(), target_ns_ ? target_ns_ : kSecondNs / 60);
    if (!session_ && !refused_) say_("the frame hint: the session of %zu threads was refused", tids.size());
    refused_ = !session_;
    tids_ = session_ ? std::move(tids) : std::vector<int32_t>();
  }

  // Once a second while frames are reported: how many, their median and longest time, and
  // the target.
  void note(int64_t now, int64_t actual_ns) {
    if (times_.size() < kTimes) times_.push_back(actual_ns);
    if (!since_) since_ = now;
    if (now - since_ < kSecondNs) return;
    std::sort(times_.begin(), times_.end());
    say_("the frame hint: %zu frames in %.2f s took %.1f ms from swap to picture at the median (longest %.1f) "
         "against %.2f ms; %zu threads",
         times_.size(), (now - since_) / 1e9, times_[times_.size() / 2] / 1e6, times_.back() / 1e6,
         target_ns_ / 1e6, tids_.size());
    times_.clear();
    since_ = now;
  }

  void (*say_)(const char* fmt, ...);
  std::mutex lock_;  // all below
  bool loaded_ = false, refused_ = false;
  void* manager_ = nullptr;
  void* session_ = nullptr;
  CreateSession create_ = nullptr;
  UpdateTarget update_target_ = nullptr;
  ReportActual report_ = nullptr;
  CloseSession close_ = nullptr;
  SetThreads set_threads_ = nullptr;
  std::vector<int32_t> tids_;  // the session's
  int64_t threads_at_ = 0;     // when they were last read
  int64_t target_ns_ = 0;
  int64_t since_ = 0;
  std::vector<int64_t> times_;
};

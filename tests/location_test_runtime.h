#pragma once

#include <huxerui/app.h>

#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <stdexcept>

namespace huxerui::location::testing {

inline void Check(bool condition, const char* message) {
  if (!condition) throw std::runtime_error(message);
}

class TestRuntime final : public huxerui::Runtime {
public:
  explicit TestRuntime(const huxerui::Application& application)
      : Runtime([this](std::function<void()> callback) {
          std::lock_guard lock(mutex_);
          pending_.push_back(std::move(callback));
        }) {
    InitializeApplication(application, huxerui::LaunchActivation{}, huxerui::ApplicationLifecycleState::Active);
  }

  ~TestRuntime() override { Retire(); }

  void Shutdown() { Retire(); }

  void SetLifecycle(huxerui::ApplicationLifecycleState state) {
    UpdateApplicationLifecycleState(state);
    Pump();
  }

  std::size_t Pending() const {
    std::lock_guard lock(mutex_);
    return pending_.size();
  }

  void Pump() {
    std::size_t iterations = 0;
    while (Pending()) {
      Check(++iterations < 200, "The application callback queue did not settle.");
      std::function<void()> callback;
      {
        std::lock_guard lock(mutex_);
        callback = std::move(pending_.front());
        pending_.pop_front();
      }
      callback();
    }
  }

#if defined(__EMSCRIPTEN__)
  void FireDueTimers() {
    std::vector<std::function<void()>> callbacks;
    {
      std::lock_guard lock(mutex_);
      for (auto& [id, cb] : timers_) callbacks.push_back(std::move(cb));
      timers_.clear();
    }
    for (auto& cb : callbacks) {
      if (cb) cb();
    }
    Pump();
  }

  std::function<void()> ScheduleTimerAt(std::chrono::steady_clock::time_point,
                                        std::function<void()> callback) override {
    std::uint64_t id = 0;
    {
      std::lock_guard lock(mutex_);
      id = next_timer_id_++;
      timers_[id] = std::move(callback);
    }
    return [this, id] {
      std::lock_guard lock(mutex_);
      timers_.erase(id);
    };
  }
#endif

private:
  void OnRuntimeStopped() override {}

  mutable std::mutex mutex_;
  std::deque<std::function<void()>> pending_;
#if defined(__EMSCRIPTEN__)
  std::map<std::uint64_t, std::function<void()>> timers_;
  std::uint64_t next_timer_id_ = 1;
#endif
};

} // namespace huxerui::location::testing

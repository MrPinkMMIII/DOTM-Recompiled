// Achievement toast that joins the ImGui drawer only while a toast is on screen.
//
// The SDK's AchievementToastDialog stays registered as an ImGui dialog for the whole session, so
// the presenter always has a UI drawer: every frame is painted by the UI thread (paced by UI
// ticks), and each guest frame was presented twice - once for the guest output request and once
// more for the continuous UI repaint (gamescope showed 2x the game FPS with 0.1 ms / N ms frame
// pairs). Without a drawer the guest output thread presents each frame directly, exactly once.

#pragma once

#include <algorithm>
#include <chrono>
#include <memory>
#include <mutex>

#include <rex/ui/overlay/achievement_toast.h>
#include <rex/ui/windowed_app_context.h>

class TF3LazyToast : public rex::ui::AchievementToastDialog {
 public:
  TF3LazyToast(rex::ui::WindowedAppContext& ctx, rex::ui::ImGuiDrawer* drawer,
               rex::ui::ImmediateDrawer* immediate_drawer, rex::Runtime* runtime)
      : AchievementToastDialog(drawer, immediate_drawer, runtime), ctx_(ctx) {
    drawer->RemoveDialog(this);  // the ImGuiDialog constructor registered it
  }
  ~TF3LazyToast() override { *alive_ = false; }

  // Any thread (guest threads unlock achievements).
  void Push(const rex::system::AchievementEvent& event) override {
    AchievementToastDialog::Push(event);
    {
      std::lock_guard<std::mutex> lock(mutex_);
      hide_at_ = std::max(hide_at_, Clock::now()) + kToastTime;
    }
    ctx_.CallInUIThread([this, alive = alive_] {
      if (*alive) imgui_drawer()->AddDialog(this);
    });
  }

 protected:
  void OnDraw(ImGuiIO& io) override {
    AchievementToastDialog::OnDraw(io);
    std::lock_guard<std::mutex> lock(mutex_);
    if (Clock::now() > hide_at_) imgui_drawer()->RemoveDialog(this);  // safe while drawing
  }

 private:
  using Clock = std::chrono::steady_clock;
  // AchievementToastDialog shows each toast for 4.5 s once it is first drawn.
  static constexpr Clock::duration kToastTime = std::chrono::milliseconds(5500);

  rex::ui::WindowedAppContext& ctx_;
  std::shared_ptr<bool> alive_ = std::make_shared<bool>(true);  // touched on the UI thread only
  std::mutex mutex_;
  Clock::time_point hide_at_{};
};

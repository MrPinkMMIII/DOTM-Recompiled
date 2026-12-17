// foobar - ReXGlue Recompiled Project (Steam Deck / portable build)
//
// Customize your app by overriding virtual hooks from rex::ReXApp.

#pragma once

#include <filesystem>
#include <system_error>

#include <rex/filesystem.h>
#include <rex/rex_app.h>
#include <rex/runtime.h>

#include "tf3_toast.h"

void TF3_ConfigureFrameRate();  // src/tf3_patches.cpp

class FoobarApp : public rex::ReXApp {
 public:
  using rex::ReXApp::ReXApp;

  // Runs after foobar.toml / the command line are applied, before the guest video mode exists.
  void OnPreSetup(rex::RuntimeConfig& config) override {
    (void)config;
    TF3_ConfigureFrameRate();
  }

  // Toast registered only while visible, so frames are presented once (see tf3_toast.h).
  std::unique_ptr<rex::ui::AchievementNotificationDialog>
  CreateAchievementNotificationDialog() override {
    if (!imgui_drawer() || !immediate_drawer() || !runtime()) return nullptr;
    return std::make_unique<TF3LazyToast>(app_context(), imgui_drawer(), immediate_drawer(),
                                          runtime());
  }

  static std::unique_ptr<rex::ui::WindowedApp> Create(
      rex::ui::WindowedAppContext& ctx) {
    return std::unique_ptr<FoobarApp>(new FoobarApp(ctx, "foobar",
        PPCImageConfig));
  }

  // Portable layout: no command line needed (Steam Deck / Proton just starts foobar.exe).
  // The runtime resolves these paths before foobar.toml is loaded, so they cannot live in the
  // config. Unless given on the command line, look next to the exe and then up to 6 parent
  // folders for:
  //   TF3\default.xex  -> game data
  //   userdata\        -> saves, profile, achievements, shader cache
  void OnConfigurePaths(rex::PathConfig& paths) override {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path exe_dir = rex::filesystem::GetExecutableFolder();
    auto find_up = [&](auto&& match) -> fs::path {
      fs::path dir = exe_dir;
      for (int i = 0; i < 7 && !dir.empty(); ++i) {
        if (fs::path found = match(dir); !found.empty()) return found;
        fs::path parent = dir.parent_path();
        if (parent == dir) break;
        dir = parent;
      }
      return {};
    };
    if (paths.game_data_root.empty()) {
      paths.game_data_root = find_up([&](const fs::path& d) {
        fs::path c = d / "TF3";
        return fs::exists(c / "default.xex", ec) ? c : fs::path();
      });
    }
    if (REXCVAR_GET(user_data_root).empty()) {
      fs::path user = find_up([&](const fs::path& d) {
        fs::path c = d / "userdata";
        return fs::is_directory(c, ec) ? c : fs::path();
      });
      if (!user.empty()) {
        paths.user_data_root = user;
        if (REXCVAR_GET(cache_root).empty()) paths.cache_root = user / "cache";
      }
    }
  }
};

// TF3Launcher - small settings launcher for the TF3 recompilation (foobar.exe).
//
// Lives next to foobar.exe. Shows the main graphics settings and the keyboard layout, writes them
// to foobar.toml (keeping every other line of the file), then starts foobar.exe and waits for it
// to exit. Plain Win32 + GDI with no dependencies, so it runs the same on Windows and under Proton
// (Steam Deck). Controls: gamepad (d-pad / left stick, A, B, Start), keyboard (arrows, Enter,
// Esc), mouse/touch. Command-line arguments are passed through to foobar.exe.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <xinput.h>

#include <algorithm>
// GDI+ (background picture) expects min/max; NOMINMAX hides the macros.
#include <objidl.h>
namespace Gdiplus {
using std::max;
using std::min;
}  // namespace Gdiplus
#include <gdiplus.h>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

// ---------------------------------------------------------------------------------------------
// Launcher strings use the current language at draw time.
bool g_english = true;

const wchar_t* Tr(const wchar_t* russian, const wchar_t* english) {
  return g_english ? english : russian;
}

struct LocalizedText {
  const wchar_t* russian;
  const wchar_t* english = nullptr;

  LocalizedText(const wchar_t* russian, const wchar_t* english = nullptr)
      : russian(russian), english(english) {}

  const wchar_t* Get() const { return Tr(russian, english ? english : russian); }
};

constexpr char kLauncherLanguageKey[] = "launcher_language";
constexpr int kRussian = 0, kEnglish = 1;

const wchar_t* LauncherTitle() {
  return Tr(L"Transformers: Dark of the Moon — запуск",
            L"Transformers: Dark of the Moon — Launcher");
}

// Main page settings

struct Option {
  LocalizedText text;
  const char* value;   // TOML value as written to the file
  const char* value2;  // value of Setting::key2 (nullptr = same as value)
};

struct Setting {
  LocalizedText label;
  LocalizedText hint;
  const char* key;   // foobar.toml key; nullptr = GPU preference (registry) or page link
  const char* key2;  // second key set by the same choice (nullptr = none)
  std::vector<Option> options;  // empty = link to the keyboard page
  int def;                      // option used when the key is absent from foobar.toml
  int cur = 0;
  bool visible = true;
};

std::vector<Setting> g_settings = {
    {{L"Язык лаунчера", L"Launcher language"},
     {L"Язык интерфейса сохраняется сразу.", L"The launcher language is saved immediately."},
     kLauncherLanguageKey, nullptr, {{L"Русский", "ru"}, {L"English", "en"}}, kEnglish},
    {{L"Экран", L"Display"}, {L"Полный экран или окно (в окне удобно держать рядом другие программы).", L"Choose fullscreen or windowed mode."},
     "fullscreen", nullptr,
     {{{L"Полный экран", L"Fullscreen"}, "true"}, {{L"Окно", L"Windowed"}, "false"}}, 0},
    {{L"Частота кадров", L"Frame rate"},
     {L"Ровно идёт частота, на которую делится частота экрана: 90 Гц — 30/45/90, 60 Гц — 30/60, 120 Гц "
     L"— 30/60/120. «В тяжёлых сценах 30»: если игра не успевает, ровные 30. Лимит кадров Дека выключи.", L"Choose a rate that divides your refresh rate. The adaptive option targets 60 FPS and drops to 30 FPS in demanding scenes. Disable the Steam Deck frame limiter."},
     "tf3_fps", "tf3_fps_adaptive",
     {{{L"30 FPS (как на консоли)", L"30 FPS (console)"}, "30", "false"}, {L"45 FPS", "45", "false"},
      {L"60 FPS", "60", "false"}, {{L"60 FPS, в тяжёлых сценах 30", L"60 FPS, 30 in demanding scenes"}, "60", "true"},
      {L"90 FPS", "90", "false"}, {L"120 FPS", "120", "false"}},
     2},
    {{L"Разрешение рендера", L"Render resolution"},
     {L"Больше — чётче, но тяжелее для видеокарты. 1600×900 и 1920×1080: 3D-мир в этом разрешении, "
     L"меню — 2560×1440 (эмулятор умеет только целые 2x/3x). 0.5x — для слабых: 3D вдвое меньше.", L"Higher settings sharpen the image and cost more GPU time. The 900p and 1080p presets render the menu at 2560×1440. At 0.5x, the 3D scene uses half the resolution."},
     "resolution_scale", "tf3_3d_scale",
     // 3D share like the game's own (1040 of 1280 = 81 %): 2x with 50 % = 3D 1280x720 (of 1600x900),
     // 2x with 60 % = 3D 1536x864 (of 1920x1080); 50 and 60 are tested tf3_3d_scale values.
     {{L"0.5x", "1", "50"}, {L"1x", "1", "0"}, {L"1600×900", "2", "50"}, {L"1920×1080", "2", "60"},
      {L"2x", "2", "0"}, {L"3x", "3", "0"}},
     1},
    {{L"Сглаживание", L"Anti-aliasing"},
     {L"FXAA сглаживает «лесенки» на краях почти бесплатно; сильное — мягче, но чуть размывает.", L"FXAA smooths jagged edges at low cost. Strong FXAA is softer and can blur the image."},
     "swap_post_effect", nullptr,
     {{{L"Выкл", L"Off"}, "\"none\""}, {L"FXAA", "\"fxaa\""}, {{L"FXAA (сильное)", L"FXAA (strong)"}, "\"fxaa_extreme\""}}, 0},
    {{L"Анизотропная фильтрация", L"Anisotropic filtering"},
     {L"Чёткость текстур под углом (дорога, земля). «Как в игре» — это 2x.", L"Improves texture clarity at an angle, such as on roads. The game default is 2x."},
     "anisotropic_override", nullptr,
     {{{L"Как в игре", L"Game default"}, "-1"}, {L"4x", "3"}, {L"8x", "4"}, {L"16x", "5"}},
     1},
    {{L"Пропорции", L"Aspect ratio"},
     {L"«16:10 нативно» — игра рисует 1280×800 на весь экран без растяжения (обзор чуть выше): для "
     L"Steam Deck и других экранов 16:10. На экранах 16:9 оставь «16:9».", L"Native 16:10 renders at 1280×800 without stretching and suits Steam Deck and other 16:10 displays. Select 16:9 for a 16:9 display."},
     "present_letterbox", "tf3_16_10",
     {{{L"16:9 с чёрными полосами", L"16:9 letterboxed"}, "true", "false"}, {{L"16:10 нативно", L"Native 16:10"}, "true", "true"}},
     0},
    {{L"Геймпад", L"Controller"},
     {L"XInput меньше нагружает процессор под Proton (SDL будит игру каждые 3 мс, чтобы опросить "
     L"геймпад). Если кнопки Дека не работают — выбери SDL.", L"XInput uses less CPU under Proton. Try SDL if the Steam Deck controls do not respond."},
     "input_backend", nullptr,
     {{{L"XInput (рекомендуется)", L"XInput (recommended)"}, "\"xinput\""}, {L"SDL", "\"sdl\""}}, 0},
    {{L"Клавиатура и мышь", L"Keyboard and mouse"},
     {L"Управление с клавиатуры и мыши (мышь — камера). Геймпад работает всегда. Без клавиатуры "
     L"держи выключенным: лишняя нагрузка на процессор.", L"Use the mouse for the camera and the keyboard for actions. The controller remains active. Turn this off if you only use a controller."},
     "mnk_mode", "mnk_mouse",
     {{{L"Выкл", L"Off"}, "false"}, {{L"Вкл", L"On"}, "true"}}, 0},
    {{L"Раскладка клавиатуры", L"Keyboard bindings"},
     {L"Какая клавиша за что отвечает: посмотреть и переназначить.", L"View or change key assignments."},
     nullptr, nullptr, {}, 0},
    {{L"Видеокарта", L"Graphics adapter"},
     {L"Для ноутбуков с двумя видеокартами: «Высокая производительность» = дискретная (NVIDIA/AMD).", L"On laptops with two GPUs, High performance selects the discrete GPU."},
     nullptr, nullptr,
     {{{L"Выбор Windows", L"Windows default"}, "0"}, {{L"Энергосбережение", L"Power saving"}, "1"}, {{L"Высокая производительность", L"High performance"}, "2"}}, 2},
};

bool IsLauncherLanguage(const Setting& s) { return s.key == kLauncherLanguageKey; }
bool IsPageLink(const Setting& s) { return s.options.empty(); }
bool IsGpuPreference(const Setting& s) { return !s.key && !s.options.empty(); }

// ---------------------------------------------------------------------------------------------
// Keyboard layout (keybind_* cvars of the runtime's mnk input driver)

struct Bind {
  const char* name;  // keybind_<name>
  LocalizedText label;
  const char* def;  // Fall of Cybertron style default
  std::string keys;
};

std::vector<Bind> g_binds = {
    {"lstick_up", {L"Вперёд", L"Move forward"}, "W"},
    {"lstick_down", {L"Назад", L"Move backward"}, "S"},
    {"lstick_left", {L"Влево", L"Move left"}, "A"},
    {"lstick_right", {L"Вправо", L"Move right"}, "D"},
    {"a", {L"Прыжок (A)", L"Jump (A)"}, "Space"},
    {"lstick_press", {L"Трансформация (L3)", L"Transform (L3)"}, "F"},
    {"right_trigger", {L"Огонь (RT)", L"Fire (RT)"}, "LMB"},
    {"left_trigger", {L"Прицел / машина (LT)", L"Aim / vehicle (LT)"}, "RMB"},
    {"rstick_press", {L"Ближний бой (R3)", L"Melee (R3)"}, "MMB,V"},
    {"x", {L"Действие / перезарядка (X)", L"Interact / reload (X)"}, "E,R"},
    {"b", {L"Граната / назад (B)", L"Grenade / back (B)"}, "G,Backspace"},
    {"y", {L"Смена оружия (Y)", L"Switch weapon (Y)"}, "X"},
    {"left_shoulder", {L"Способность / захват (LB)", L"Ability / grab (LB)"}, "Q"},
    {"right_shoulder", {L"Способность / рывок (RB)", L"Ability / dash (RB)"}, "CapsLock,Z"},
    {"back", {L"Задачи (Back)", L"Objectives (Back)"}, "T,Tab"},
    {"start", {L"Пауза / меню (Start)", L"Pause / menu (Start)"}, "Escape,Return"},
    {"dpad_up", {L"Крестовина: вверх", L"D-pad up"}, "1"},
    {"dpad_right", {L"Крестовина: вправо", L"D-pad right"}, "2"},
    {"dpad_down", {L"Крестовина: вниз", L"D-pad down"}, "3"},
    {"dpad_left", {L"Крестовина: влево", L"D-pad left"}, "4"},
    {"rstick_up", {L"Камера вверх", L"Camera up"}, "Up"},
    {"rstick_down", {L"Камера вниз", L"Camera down"}, "Down"},
    {"rstick_left", {L"Камера влево", L"Camera left"}, "Left"},
    {"rstick_right", {L"Камера вправо", L"Camera right"}, "Right"},
};

const char* const kSensitivities[] = {"0.5", "0.75", "1.0", "1.25", "1.5", "1.75", "2.0", "2.5", "3.0"};
constexpr int kSensitivityCount = int(std::size(kSensitivities));
constexpr int kSensitivityDefault = 4;  // 1.5
int g_sensitivity = kSensitivityDefault;

// Windows virtual-key code -> key name understood by the runtime (src/ui/keybinds.cpp).
std::string KeyName(UINT vk) {
  if (vk >= 'A' && vk <= 'Z') return std::string(1, char(vk));
  if (vk >= '0' && vk <= '9') return std::string(1, char(vk));
  if (vk >= VK_F1 && vk <= VK_F24) return "F" + std::to_string(vk - VK_F1 + 1);
  if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return "Numpad" + std::to_string(vk - VK_NUMPAD0);
  switch (vk) {
    case VK_OEM_3: return "Backtick";
    case VK_OEM_MINUS: return "Minus";
    case VK_OEM_PLUS: return "Plus";
    case VK_OEM_COMMA: return "Comma";
    case VK_OEM_PERIOD: return "Period";
    case VK_OEM_1: return "Semicolon";
    case VK_OEM_2: return "Slash";
    case VK_OEM_5: return "Backslash";
    case VK_OEM_4: return "LBracket";
    case VK_OEM_6: return "RBracket";
    case VK_OEM_7: return "Quote";
    case VK_ESCAPE: return "Escape";
    case VK_RETURN: return "Return";
    case VK_SPACE: return "Space";
    case VK_TAB: return "Tab";
    case VK_BACK: return "Backspace";
    case VK_DELETE: return "Delete";
    case VK_INSERT: return "Insert";
    case VK_HOME: return "Home";
    case VK_END: return "End";
    case VK_PRIOR: return "PageUp";
    case VK_NEXT: return "PageDown";
    case VK_LEFT: return "Left";
    case VK_RIGHT: return "Right";
    case VK_UP: return "Up";
    case VK_DOWN: return "Down";
    case VK_ADD: return "NumpadPlus";
    case VK_SUBTRACT: return "NumpadMinus";
    case VK_MULTIPLY: return "NumpadStar";
    case VK_DIVIDE: return "NumpadSlash";
    case VK_PAUSE: return "Pause";
    case VK_CAPITAL: return "CapsLock";
    case VK_NUMLOCK: return "NumLock";
    case VK_SCROLL: return "ScrollLock";
    case VK_LBUTTON: return "LMB";
    case VK_RBUTTON: return "RMB";
    case VK_MBUTTON: return "MMB";
  }
  return {};
}

std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }

// Key name as shown to the player.
std::wstring DisplayKey(const std::string& name) {
  static const struct { const char* name; LocalizedText text; } kNames[] = {
      {"LMB", {L"ЛКМ", L"LMB"}}, {"RMB", {L"ПКМ", L"RMB"}}, {"MMB", {L"Колесо", L"MMB"}}, {"Space", {L"Пробел", L"Space"}},
      {"Return", L"Enter"}, {"Escape", L"Esc"}, {"CapsLock", L"Caps Lock"},
      {"Up", {L"Стрелка вверх", L"Up arrow"}}, {"Down", {L"Стрелка вниз", L"Down arrow"}}, {"Left", {L"Стрелка влево", L"Left arrow"}},
      {"Right", {L"Стрелка вправо", L"Right arrow"}}, {"Backtick", L"`"}, {"Semicolon", L";"}, {"Quote", L"'"},
      {"Comma", L","}, {"Period", L"."}, {"Slash", L"/"}, {"Backslash", L"\\"},
      {"LBracket", L"["}, {"RBracket", L"]"}, {"Minus", L"-"}, {"Plus", L"="},
  };
  for (const auto& n : kNames) {
    if (name == n.name) return n.text.Get();
  }
  return Widen(name);
}

std::vector<std::string> SplitKeys(const std::string& keys) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos <= keys.size()) {
    size_t comma = keys.find(',', pos);
    std::string k = keys.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
    k.erase(0, k.find_first_not_of(' '));
    k.erase(k.find_last_not_of(' ') + 1);
    if (!k.empty()) out.push_back(k);
    if (comma == std::string::npos) break;
    pos = comma + 1;
  }
  return out;
}

std::wstring DisplayKeys(const std::string& keys) {
  std::wstring out;
  for (const auto& k : SplitKeys(keys)) {
    if (!out.empty()) out += L", ";
    out += DisplayKey(k);
  }
  return out.empty() ? L"—" : out;
}

// ---------------------------------------------------------------------------------------------
// foobar.toml

fs::path g_dir;  // folder of the launcher (= folder of foobar.exe)
bool g_wine = false;

std::string Trim(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r");
  if (b == std::string::npos) return {};
  size_t e = s.find_last_not_of(" \t\r");
  return s.substr(b, e - b + 1);
}

std::string Unquote(std::string v) {
  v = Trim(v);
  if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'') && v.back() == v.front()) {
    v = v.substr(1, v.size() - 2);
  }
  return v;
}

// Value as a comparable token: no quotes, lower case.
std::string Normalize(std::string v) {
  v = Unquote(v);
  std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return char(std::tolower(c)); });
  return v;
}

// "key = value  # comment" -> key, value. Returns false for comments / sections / garbage.
bool ParseLine(const std::string& line, std::string& key, std::string& value) {
  std::string t = Trim(line);
  if (t.empty() || t[0] == '#' || t[0] == '[') return false;
  size_t eq = t.find('=');
  if (eq == std::string::npos) return false;
  key = Trim(t.substr(0, eq));
  std::string v = Trim(t.substr(eq + 1));
  if (!v.empty() && (v[0] == '"' || v[0] == '\'')) {
    size_t close = v.find(v[0], 1);
    value = close == std::string::npos ? v : v.substr(0, close + 1);
  } else {
    size_t hash = v.find('#');
    value = Trim(hash == std::string::npos ? v : v.substr(0, hash));
  }
  return !key.empty();
}

struct ConfigFile {
  std::vector<std::string> lines;
  bool crlf = false;
  bool header_added = false;

  void Load(const fs::path& path) {
    lines.clear();
    std::ifstream f(path, std::ios::binary);
    if (!f) return;
    std::string data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    if (data.size() >= 3 && data.compare(0, 3, "\xEF\xBB\xBF") == 0) data.erase(0, 3);
    crlf = data.find("\r\n") != std::string::npos;
    size_t pos = 0;
    while (pos <= data.size()) {
      size_t nl = data.find('\n', pos);
      std::string line = data.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines.push_back(line);
      if (nl == std::string::npos) break;
      pos = nl + 1;
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
  }

  bool Get(const std::string& key, std::string& value) const {
    std::string k, v;
    for (const auto& line : lines) {
      if (ParseLine(line, k, v) && k == key) {
        value = v;
        return true;
      }
    }
    return false;
  }

  void Set(const std::string& key, const std::string& value) {
    std::string k, v;
    std::string text = key + " = " + value;
    for (auto& line : lines) {
      if (ParseLine(line, k, v) && k == key) {
        line = text;
        return;
      }
    }
    if (!header_added) {
      lines.push_back("");
      lines.push_back("# Settings from TF3Launcher.exe");
      header_added = true;
    }
    lines.push_back(text);
  }

  // A key that appears twice makes the whole file invalid TOML, and the game then silently ignores
  // ALL settings (it reads foobar.toml before its log starts). Keep the first, comment out the rest.
  void CommentOutDuplicates() {
    std::vector<std::string> seen;
    std::string k, v;
    for (auto& line : lines) {
      if (!ParseLine(line, k, v)) continue;
      if (std::find(seen.begin(), seen.end(), k) != seen.end()) {
        line = "# duplicate, ignored: " + line;
      } else {
        seen.push_back(k);
      }
    }
  }

  bool Save(const fs::path& path) {
    CommentOutDuplicates();
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    const char* nl = crlf ? "\r\n" : "\n";
    for (const auto& line : lines) f << line << nl;
    return bool(f);
  }
};

const wchar_t kGpuPrefKey[] = L"Software\\Microsoft\\DirectX\\UserGpuPreferences";

int ReadGpuPreference(const fs::path& exe) {
  wchar_t buf[64] = {};
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_CURRENT_USER, kGpuPrefKey, exe.c_str(), RRF_RT_REG_SZ, nullptr, buf,
                   &size) != ERROR_SUCCESS) {
    return -1;
  }
  const wchar_t* p = wcsstr(buf, L"GpuPreference=");
  return p ? _wtoi(p + 14) : -1;
}

void WriteGpuPreference(const fs::path& exe, int pref) {
  HKEY key;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, kGpuPrefKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key,
                      nullptr) != ERROR_SUCCESS) {
    return;
  }
  std::wstring value = L"GpuPreference=" + std::to_wstring(pref) + L";";
  RegSetValueExW(key, exe.c_str(), 0, REG_SZ, reinterpret_cast<const BYTE*>(value.c_str()),
                 DWORD((value.size() + 1) * sizeof(wchar_t)));
  RegCloseKey(key);
}

fs::path ConfigPath() { return g_dir / L"foobar.toml"; }
fs::path LauncherPreferencesPath() { return g_dir / L"TF3Launcher.ini"; }

void LoadLauncherLanguage() {
  wchar_t language[16]{};
  GetPrivateProfileStringW(L"Launcher", L"Language", L"", language,
                           DWORD(std::size(language)), LauncherPreferencesPath().c_str());
  if (wcscmp(language, L"en") == 0) {
    g_english = true;
  } else if (wcscmp(language, L"ru") == 0) {
    g_english = false;
  } else {
    g_english = PRIMARYLANGID(GetUserDefaultUILanguage()) != LANG_RUSSIAN;
  }
}

bool SaveLauncherLanguage() {
  return WritePrivateProfileStringW(L"Launcher", L"Language", g_english ? L"en" : L"ru",
                                    LauncherPreferencesPath().c_str()) != FALSE;
}

fs::path GameExe() { return g_dir / L"foobar.exe"; }

// Same rule as TF3_ConfigureFrameRate in the game (src/tf3_patches.cpp): the highest rate <= 60
// that divides the screen refresh rate.
int AutoFps(int hz) {
  if (hz >= 58 && hz <= 61) return 60;
  if (hz < 20) return 60;
  const int refreshes_per_frame = (hz + 59) / 60;
  return (hz + refreshes_per_frame / 2) / refreshes_per_frame;
}

int ScreenHz() {
  DEVMODEW mode = {};
  mode.dmSize = sizeof(mode);
  if (!EnumDisplaySettingsW(nullptr, ENUM_CURRENT_SETTINGS, &mode) || mode.dmDisplayFrequency <= 1) {
    return 0;
  }
  return int(mode.dmDisplayFrequency);
}

// The frame rate choices carry no refresh-rate notes any more: under Proton the reported rate is the
// panel's maximum, not the one set in the Deck's menu. How a rate sits on 60/90/120 Hz screens is
// measured by the game instead ("TF3 pacing" lines in the log).
void LoadSettings() {
  std::error_code ec;
  // First run of the Windows build: start from the keyboard layout file (like play.ps1 does).
  if (!fs::exists(ConfigPath(), ec)) {
    fs::path dir = g_dir;
    for (int i = 0; i < 5 && !dir.empty(); ++i) {
      if (fs::exists(dir / L"keyboard.toml", ec)) {
        fs::copy_file(dir / L"keyboard.toml", ConfigPath(), ec);
        break;
      }
      if (dir.parent_path() == dir) break;
      dir = dir.parent_path();
    }
  }
  ConfigFile cfg;
  cfg.Load(ConfigPath());
  for (auto& s : g_settings) {
    s.cur = s.def;
    if (IsLauncherLanguage(s)) {
      s.cur = g_english ? kEnglish : kRussian;
      continue;
    }
    if (IsPageLink(s)) continue;
    if (IsGpuPreference(s)) {
      s.visible = !g_wine;  // Windows hybrid-GPU setting; meaningless under Proton
      int pref = ReadGpuPreference(GameExe());
      if (pref >= 0 && pref < int(s.options.size())) s.cur = pref;
      continue;
    }
    if (std::string(s.key) == "input_backend") s.visible = g_wine;  // Proton CPU cost only
    // A value without a choice here (a removed one) falls back to the default.
    std::string value, value2 = "false";
    if (!cfg.Get(s.key, value)) continue;
    if (s.key2) cfg.Get(s.key2, value2);
    // tf3_fps 0 ("as the screen", removed): the rate it meant on this screen. Under Proton the game
    // sees only the panel's maximum, so the fixed choices say what really happens.
    if (std::string(s.key) == "tf3_fps" && Normalize(value) == "0") value = std::to_string(AutoFps(ScreenHz()));
    // 45 with the heavy-scene 30 is not offered: it becomes 60 with the heavy-scene 30.
    if (std::string(s.key) == "tf3_fps" && Normalize(value) == "45" && Normalize(value2) == "true") value = "60";
    const std::string n = Normalize(value), n2 = Normalize(value2);
    // Prefer the option matching both keys; otherwise the default one if the main key matches it
    // (resolution_scale 1 without a known tf3_3d_scale = 1x, not 0.5x), else the first match.
    int key_only = -1, both = -1;
    for (size_t i = 0; i < s.options.size(); ++i) {
      const Option& o = s.options[i];
      if (Normalize(o.value) != n) continue;
      if (key_only < 0 || int(i) == s.def) key_only = int(i);
      if (s.key2 && both < 0 && Normalize(o.value2 ? o.value2 : o.value) == n2) both = int(i);
    }
    if (both >= 0) s.cur = both;
    else if (key_only >= 0) s.cur = key_only;
  }
  for (auto& b : g_binds) {
    std::string value;
    b.keys = cfg.Get(std::string("keybind_") + b.name, value) ? Unquote(value) : b.def;
  }
  std::string sens;
  if (cfg.Get("mnk_sensitivity", sens)) {
    const double v = atof(Unquote(sens).c_str());
    double best = 1e9;
    for (int i = 0; i < kSensitivityCount; ++i) {
      const double d = std::abs(atof(kSensitivities[i]) - v);
      if (d < best) best = d, g_sensitivity = i;
    }
  }
}

// Settings the game needs to run well (play.ps1 used to pass them on the command line). Added only
// when foobar.toml does not have them, so hand-made changes stay.
const char* const kRequired[][2] = {
    {"gpu_plugin", "\"xenos\""},
    {"render_target_path_d3d12", "\"rtv\""},       // much faster than ROV on laptop GPUs
    {"async_shader_compilation", "true"},          // no freezes while shaders compile
    {"d3d12_readback_resolve", "false"},
    {"gpu_allow_invalid_fetch_constants", "true"},  // Xenia Canary default
    {"vsync", "true"},                              // guest vblank at 60 Hz
    {"d3d12_queue_priority", "1"},
};

// Settings that used to be choices and only made things worse: overwritten, so an old foobar.toml
// cannot keep them. The command line still overrides these for tests.
const char* const kForced[][2] = {
    {"tf3_vblank_lock", "false"},  // true: a late frame waits a whole vblank (60 -> 30, 45 -> 22.5)
    // 2 = 3 in FPS and lag since the EDRAM speed-ups; 1 costs ~10 % FPS for ~9 ms (2026-11-04).
    {"tf3_gpu_queued_frames", "2"},
};

bool SaveSettings() {
  ConfigFile cfg;
  cfg.Load(ConfigPath());
  for (const auto& kv : kRequired) {
    std::string existing;
    if (!cfg.Get(kv[0], existing)) cfg.Set(kv[0], kv[1]);
  }
  for (const auto& kv : kForced) cfg.Set(kv[0], kv[1]);
  for (const auto& s : g_settings) {
    if (!s.visible || IsPageLink(s) || IsLauncherLanguage(s)) continue;
    const Option& o = s.options[s.cur];
    if (IsGpuPreference(s)) {
      WriteGpuPreference(GameExe(), atoi(o.value));
      continue;
    }
    cfg.Set(s.key, o.value);
    if (s.key2) cfg.Set(s.key2, o.value2 ? o.value2 : o.value);
  }
  cfg.Set("mnk_sensitivity", kSensitivities[g_sensitivity]);
  for (const auto& b : g_binds) cfg.Set(std::string("keybind_") + b.name, "\"" + b.keys + "\"");
  return cfg.Save(ConfigPath());
}

// ---------------------------------------------------------------------------------------------
// Window state

enum class Page { kMain, kKeys };
Page g_page = Page::kMain;

HWND g_hwnd;
bool g_launch = false;
float g_scale = 1.0f;
HFONT g_font_title, g_font_sub, g_font_row, g_font_small, g_font_hint, g_font_button;

// Focus. Main page: index into MainNav() (visible settings, then the two buttons).
// Keyboard page: 0 = mouse sensitivity, 1..24 = g_binds, kKeysDone / kKeysReset = buttons.
int g_focus = 0;
int g_keys_focus = 0;
constexpr int kPlay = -1, kExit = -2;
constexpr int kButtons = 2;  // kPlay, kExit at the end of MainNav()
constexpr int kKeysItems = 25;  // sensitivity + 24 binds
constexpr int kKeysPerColumn = 13;
constexpr int kKeysDone = 100, kKeysReset = 101;
bool g_capture = false;   // waiting for a key for g_binds[g_keys_focus - 1]
std::wstring g_message;  // one-off message in the hint area (both pages)

// Layout in design units (1000 x 640), scaled to the client area.
constexpr int kDesignW = 1000, kDesignH = 660;
// Rows start below the logo: RowTop() + rows * 36 + 66 (hint) + 46 (buttons) <= kDesignH; the logo
// gets the space the rows leave (10 rows: 168, 12 rows: 108 = the old text-only header).
constexpr int kRowH = 36, kRowX0 = 40, kRowX1 = 960, kValueX0 = 540;
constexpr int kKeysTop = 104, kKeysRowH = 33;

std::vector<int> MainNav() {
  std::vector<int> nav;
  for (int i = 0; i < int(g_settings.size()); ++i) {
    if (g_settings[i].visible) nav.push_back(i);
  }
  nav.push_back(kPlay);
  nav.push_back(kExit);
  return nav;
}

int FocusedItem() {
  auto nav = MainNav();
  g_focus = std::clamp(g_focus, 0, int(nav.size()) - 1);
  return nav[g_focus];
}

RECT Scaled(int x0, int y0, int x1, int y1) {
  return {LONG(x0 * g_scale), LONG(y0 * g_scale), LONG(x1 * g_scale), LONG(y1 * g_scale)};
}

int RowTop() {
  const int rows = int(MainNav().size()) - kButtons;
  return std::clamp(kDesignH - 8 - 46 - 66 - rows * kRowH, 108, 168);
}

RECT RowRect(int nav_index) {
  return Scaled(kRowX0, RowTop() + nav_index * kRowH, kRowX1, RowTop() + (nav_index + 1) * kRowH - 4);
}
int ButtonsTop() { return RowTop() + (int(MainNav().size()) - kButtons) * kRowH + 66; }
RECT PlayRect() { int y = ButtonsTop(); return Scaled(600, y, 790, y + 46); }
RECT ExitRect() { int y = ButtonsTop(); return Scaled(806, y, 960, y + 46); }

RECT KeyRect(int item) {
  const int col = item / kKeysPerColumn, row = item % kKeysPerColumn;
  const int x0 = col == 0 ? 40 : 510, x1 = col == 0 ? 490 : 960;
  return Scaled(x0, kKeysTop + row * kKeysRowH, x1, kKeysTop + (row + 1) * kKeysRowH - 3);
}
constexpr int kKeysButtonsTop = kKeysTop + kKeysPerColumn * kKeysRowH + 50;
RECT KeysDoneRect() { return Scaled(806, kKeysButtonsTop, 960, kKeysButtonsTop + 42); }
RECT KeysResetRect() { return Scaled(600, kKeysButtonsTop, 790, kKeysButtonsTop + 42); }

// Fonts close to the game's menu (its own has no Cyrillic, the game has no Russian version): Exo 2
// for text, Russo One for headings and buttons (both SIL OFL, files next to the launcher, loaded
// privately). Missing files = Segoe UI as before.
const wchar_t* g_face_text = L"Segoe UI";
const wchar_t* g_face_head = L"Segoe UI";
int g_head_weight = FW_BOLD;  // Russo One has only one weight; a bold one would be synthesized

void LoadFonts(const fs::path& dir) {
  auto add = [&](const wchar_t* file) {
    return AddFontResourceExW((dir / file).c_str(), FR_PRIVATE, nullptr) > 0;
  };
  if (add(L"Exo2-Regular.ttf")) {
    add(L"Exo2-Bold.ttf");
    g_face_text = L"Exo 2";
  }
  if (add(L"RussoOne-Regular.ttf")) {
    g_face_head = L"Russo One";
    g_head_weight = FW_NORMAL;
  }
}

HFONT MakeFont(int design_px, int weight, const wchar_t* face) {
  return CreateFontW(-int(design_px * g_scale), 0, 0, 0, weight, FALSE, FALSE, FALSE,
                     DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                     DEFAULT_PITCH, face);
}

void RebuildFonts() {
  for (HFONT f : {g_font_title, g_font_sub, g_font_row, g_font_small, g_font_hint, g_font_button}) {
    if (f) DeleteObject(f);
  }
  g_font_title = MakeFont(34, g_head_weight, g_face_head);
  g_font_sub = MakeFont(18, FW_NORMAL, g_face_text);
  g_font_row = MakeFont(21, FW_NORMAL, g_face_text);
  g_font_small = MakeFont(17, FW_NORMAL, g_face_text);
  g_font_hint = MakeFont(16, FW_NORMAL, g_face_text);
  g_font_button = MakeFont(22, g_head_weight, g_face_head);
}

const COLORREF kBg = RGB(14, 18, 26), kPanel = RGB(28, 35, 50), kPanelHi = RGB(40, 58, 92),
               kAccent = RGB(232, 150, 40), kText = RGB(232, 236, 244), kMuted = RGB(140, 152, 172),
               kValue = RGB(200, 206, 218);

void Fill(HDC dc, const RECT& r, COLORREF c) {
  HBRUSH b = CreateSolidBrush(c);
  FillRect(dc, &r, b);
  DeleteObject(b);
}

// Background picture: launcher_bg.jpg next to the launcher (the game's main menu art; not part of
// the source). Missing file = plain kBg. g_bg_cache = the picture scaled to cover the client area.
Gdiplus::Bitmap* g_bg_image = nullptr;
Gdiplus::Bitmap* g_logo_image = nullptr;  // launcher_logo.png, see DrawLogo
HBITMAP g_bg_cache = nullptr;
int g_bg_cache_w = 0, g_bg_cache_h = 0;

void LoadBackground(const fs::path& dir) {
  Gdiplus::GdiplusStartupInput input;
  ULONG_PTR token;
  if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) return;
  auto* image = Gdiplus::Bitmap::FromFile((dir / L"launcher_bg.jpg").c_str());
  if (image && image->GetLastStatus() == Gdiplus::Ok && image->GetWidth() > 0) {
    g_bg_image = image;
  } else {
    delete image;
  }
  auto* logo = Gdiplus::Bitmap::FromFile((dir / L"launcher_logo.png").c_str());
  if (logo && logo->GetLastStatus() == Gdiplus::Ok && logo->GetWidth() > 0) {
    g_logo_image = logo;
  } else {
    delete logo;
  }
}

// Scales the picture to cover w x h (cropping the overflowing side, centred) once per window size.
HBITMAP BackgroundBitmap(HDC dc, int w, int h) {
  if (!g_bg_image || w <= 0 || h <= 0) return nullptr;
  if (g_bg_cache && g_bg_cache_w == w && g_bg_cache_h == h) return g_bg_cache;
  if (g_bg_cache) DeleteObject(g_bg_cache);
  g_bg_cache = CreateCompatibleBitmap(dc, w, h);
  g_bg_cache_w = w;
  g_bg_cache_h = h;
  HDC mem = CreateCompatibleDC(dc);
  HGDIOBJ old = SelectObject(mem, g_bg_cache);
  {
    Gdiplus::Graphics g(mem);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
    g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
    const float iw = float(g_bg_image->GetWidth()), ih = float(g_bg_image->GetHeight());
    const float s = std::max(w / iw, h / ih);
    const float dw = iw * s, dh = ih * s;
    g.DrawImage(g_bg_image, Gdiplus::RectF((w - dw) / 2, (h - dh) / 2, dw, dh));
    // A little darker, so the grey hint text stays readable.
    Gdiplus::SolidBrush shade(Gdiplus::Color(70, 6, 8, 14));
    g.FillRectangle(&shade, 0, 0, w, h);
  }
  SelectObject(mem, old);
  DeleteDC(mem);
  return g_bg_cache;
}

// Translucent fill (alpha 0-255) for panels over the background picture; opaque without one.
void FillAlpha(HDC dc, const RECT& r, COLORREF c, BYTE alpha) {
  if (!g_bg_image || alpha == 255) return Fill(dc, r, c);
  BITMAPINFO bi = {};
  bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
  bi.bmiHeader.biWidth = 1;
  bi.bmiHeader.biHeight = 1;
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;
  void* bits = nullptr;
  HDC mem = CreateCompatibleDC(dc);
  HBITMAP px = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!px || !bits) {
    if (px) DeleteObject(px);
    DeleteDC(mem);
    return Fill(dc, r, c);
  }
  // Premultiplied BGRA.
  *static_cast<DWORD*>(bits) = (DWORD(alpha) << 24) | (DWORD(GetRValue(c) * alpha / 255) << 16) |
                               (DWORD(GetGValue(c) * alpha / 255) << 8) | DWORD(GetBValue(c) * alpha / 255);
  HGDIOBJ old = SelectObject(mem, px);
  BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
  AlphaBlend(dc, r.left, r.top, r.right - r.left, r.bottom - r.top, mem, 0, 0, 1, 1, bf);
  SelectObject(mem, old);
  DeleteObject(px);
  DeleteDC(mem);
}

constexpr BYTE kPanelAlpha = 170, kPanelHiAlpha = 220;

void Text(HDC dc, const std::wstring& s, RECT r, HFONT font, COLORREF color, UINT flags) {
  SelectObject(dc, font);
  SetTextColor(dc, color);
  DrawTextW(dc, s.c_str(), int(s.size()), &r, flags | DT_NOPREFIX);
}

void Button(HDC dc, const RECT& r, const wchar_t* text, bool hi) {
  FillAlpha(dc, r, hi ? kAccent : kPanel, hi ? 255 : kPanelHiAlpha);
  Text(dc, text, r, g_font_button, hi ? RGB(20, 16, 10) : kText, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

// The game's title logo (launcher_logo.png: cut from the title screen, soft edges in its alpha)
// into the design rectangle, keeping its proportions and centred in it. False = no picture.
bool DrawLogo(HDC dc, RECT box) {
  if (!g_logo_image) return false;
  POINT org;
  GetViewportOrgEx(dc, &org);  // GDI+ below draws in device coordinates
  const float iw = float(g_logo_image->GetWidth()), ih = float(g_logo_image->GetHeight());
  const float bw = float(box.right - box.left), bh = float(box.bottom - box.top);
  const float s = std::min(bw / iw, bh / ih), w = iw * s, h = ih * s;
  Gdiplus::Graphics g(dc);
  g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
  g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
  g.DrawImage(g_logo_image, Gdiplus::RectF(org.x + box.left + (bw - w) / 2, org.y + box.top + (bh - h) / 2, w, h));
  return true;
}

// Main page: big centred logo above the rows (its height depends on how many rows there are);
// keyboard page: a smaller one on the left.
void Header(HDC dc, const wchar_t* subtitle, bool big) {
  if (big) {
    const int sub_top = RowTop() - 36;
    if (DrawLogo(dc, Scaled(40, 6, 960, sub_top))) {
      Text(dc, subtitle, Scaled(40, sub_top, 960, sub_top + 28), g_font_sub, kMuted,
           DT_CENTER | DT_SINGLELINE | DT_VCENTER);
      return;
    }
  } else if (DrawLogo(dc, Scaled(40, 8, 340, 66))) {
    Text(dc, subtitle, Scaled(42, 70, 960, 98), g_font_sub, kMuted, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    return;
  }
  Text(dc, L"TRANSFORMERS: DARK OF THE MOON", Scaled(40, 22, 960, 66), g_font_title, kText,
       DT_LEFT | DT_SINGLELINE | DT_VCENTER);
  Text(dc, subtitle, Scaled(42, 66, 960, 96), g_font_sub, kMuted, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
}

// ‹ value › in a row (‹ › exist in every font, Proton's too, unlike geometric arrow glyphs).
void ValueWithArrows(HDC dc, RECT value, const std::wstring& text, bool hi, HFONT font) {
  const COLORREF arrow = hi ? kAccent : kMuted;
  Text(dc, L"‹", value, g_font_button, arrow, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
  Text(dc, L"›", value, g_font_button, arrow, DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
  Text(dc, text, value, font, hi ? kText : kValue, DT_CENTER | DT_SINGLELINE | DT_VCENTER);
}

// The text of the current choice. «Разрешение рендера» shows the real size, which depends on the
// «Пропорции» row (the game renders 1280x720, or 1280x800 with tf3_16_10).
std::wstring ChoiceText(const Setting& s) {
  const Option& o = s.options[s.cur];
  if (!s.key || std::string(s.key) != "resolution_scale") return o.text.Get();
  int height = 720;
  for (const auto& p : g_settings) {
    if (p.key2 && std::string(p.key2) == "tf3_16_10" && p.options[p.cur].value2 &&
        std::string(p.options[p.cur].value2) == "true") {
      height = 800;
    }
  }
  const int k = atoi(o.value);
  const int scale3d = o.value2 ? atoi(o.value2) : 0;
  auto size = [](int w, int h) { return std::to_wstring(w) + L"×" + std::to_wstring(h); };
  if (k == 1 && scale3d == 50) {  // half the 3D through tf3_3d_scale, menus 1x
    return L"0.5x — 3D " + size(640, height / 2) + Tr(L", меню чёткое", L", full-res menus");
  }
  if (k == 2 && scale3d > 0) {
    // Named after the screen the 3D share fits (the game draws 3D at ~80 % of its resolution):
    // 1280 of 1600, 1536 of 1920. 16:10 keeps the width: 1600x1000, 1920x1200.
    const int w = scale3d == 50 ? 1600 : 1920;
    return size(w, w * height / 1280) + L" (3D " + size(2 * 1280 * scale3d / 100, 2 * height * scale3d / 100) + L")";
  }
  std::wstring text = size(1280 * k, height * k);
  if (k == 1) text += Tr(L" (как на Xbox)", L" (Xbox resolution)");
  if (k == 2) text += L" (2x)";
  if (k == 3) text += L" (4K)";
  return text;
}

void PaintMain(HDC dc) {
  Header(dc, Tr(L"Настройки графики и запуска", L"Graphics and launch settings"), true);
  const auto nav = MainNav();
  const int focused = FocusedItem();
  for (int n = 0; n < int(nav.size()) - kButtons; ++n) {
    const Setting& s = g_settings[nav[n]];
    const bool hi = nav[n] == focused;
    RECT r = RowRect(n);
    FillAlpha(dc, r, hi ? kPanelHi : kPanel, hi ? kPanelHiAlpha : kPanelAlpha);
    if (hi) Fill(dc, {r.left, r.top, r.left + LONG(5 * g_scale), r.bottom}, kAccent);
    RECT label = r;
    label.left += LONG(20 * g_scale);
    Text(dc, s.label.Get(), label, g_font_row, kText, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    RECT value = {LONG(kValueX0 * g_scale), r.top, r.right - LONG(12 * g_scale), r.bottom};
    if (IsPageLink(s)) {
      Text(dc, Tr(L"Настроить  ›", L"Configure  ›"), value, g_font_row, hi ? kAccent : kValue,
           DT_RIGHT | DT_SINGLELINE | DT_VCENTER);
    } else {
      ValueWithArrows(dc, value, ChoiceText(s), hi, g_font_row);
    }
  }

  const int hint_top = RowTop() + (int(nav.size()) - kButtons) * kRowH + 4;
  std::wstring hint = g_message;
  if (hint.empty()) {
    if (focused >= 0) {
      hint = g_settings[focused].hint.Get();
    } else if (focused == kPlay) {
      hint = Tr(L"Сохранить настройки и запустить игру.", L"Save game settings and launch the game.");
    } else {
      hint = Tr(L"Выйти без запуска (изменения не сохраняются).", L"Exit without saving changes to the game settings.");
    }
  }
  Text(dc, hint, Scaled(44, hint_top, 956, hint_top + 56), g_font_hint,
       g_message.empty() ? kMuted : kAccent, DT_LEFT | DT_WORDBREAK);

  Button(dc, PlayRect(), Tr(L"ИГРАТЬ", L"PLAY"), focused == kPlay);
  Button(dc, ExitRect(), Tr(L"Выход", L"Exit"), focused == kExit);
  const int y = ButtonsTop();
  Text(dc, Tr(L"Геймпад: A — изменить / играть, B — выход\nКлавиатура: стрелки, Enter, Esc", L"Controller  A to change or play, B to exit\nKeyboard  Arrow keys, Enter, Esc"),
       Scaled(44, y - 2, 384, y + 52), g_font_hint, kMuted, DT_LEFT | DT_WORDBREAK);
}

void PaintKeys(HDC dc) {
  Header(dc, Tr(L"Раскладка клавиатуры и мыши (работает, когда включено «Клавиатура и мышь»)", L"Keyboard and mouse bindings"), false);
  for (int i = 0; i < kKeysItems; ++i) {
    const bool hi = g_keys_focus == i;
    RECT r = KeyRect(i);
    FillAlpha(dc, r, hi ? (g_capture ? RGB(92, 64, 24) : kPanelHi) : kPanel, hi ? kPanelHiAlpha : kPanelAlpha);
    if (hi) Fill(dc, {r.left, r.top, r.left + LONG(4 * g_scale), r.bottom}, kAccent);
    RECT label = r;
    label.left += LONG(14 * g_scale);
    RECT value = r;
    value.left = r.left + LONG(240 * g_scale);
    value.right -= LONG(10 * g_scale);
    if (i == 0) {
      Text(dc, Tr(L"Чувствительность мыши", L"Mouse sensitivity"), label, g_font_small, kText, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
      ValueWithArrows(dc, value, Widen(kSensitivities[g_sensitivity]), hi, g_font_small);
      continue;
    }
    const Bind& b = g_binds[i - 1];
    Text(dc, b.label.Get(), label, g_font_small, kText, DT_LEFT | DT_SINGLELINE | DT_VCENTER);
    const std::wstring keys = hi && g_capture ? Tr(L"нажми клавишу…", L"Press a key…") : DisplayKeys(b.keys);
    Text(dc, keys, value, g_font_small, hi ? (g_capture ? kAccent : kText) : kValue,
         DT_RIGHT | DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
  }

  std::wstring hint = g_message;
  if (hint.empty()) {
    if (g_capture) {
      hint = Tr(L"Нажми клавишу или кнопку мыши для «", L"Press a key or mouse button for “") + std::wstring(g_binds[g_keys_focus - 1].label.Get()) +
             Tr(L"». Esc или B — отмена.", L"”. Press Esc or B to cancel.");
    } else if (g_keys_focus == kKeysReset) {
      hint = Tr(L"Вернуть раскладку по умолчанию (в стиле Transformers: Fall of Cybertron).", L"Restore the default bindings based on Transformers: Fall of Cybertron.");
    } else if (g_keys_focus == kKeysDone) {
      hint = Tr(L"Вернуться к настройкам. Раскладка сохранится при нажатии «ИГРАТЬ».", L"Return to settings. Press PLAY to save your bindings.");
    } else if (g_keys_focus == 0) {
      hint = Tr(L"Скорость поворота камеры мышью.", L"Adjust how fast the mouse turns the camera.");
    } else {
      hint = Tr(L"Enter / A — назначить клавишу (заменит текущие). Занятая клавиша снимается с другого "
             L"действия. F3, F4, F7 и ` заняты меню игры; Shift, Ctrl и Alt назначить нельзя.", L"Press Enter or A to replace a binding. A key assigned elsewhere moves to the new action. F3, F4, F7 and ` are reserved. Shift, Ctrl and Alt are unavailable.");
    }
  }
  const int top = kKeysTop + kKeysPerColumn * kKeysRowH + 2;
  Text(dc, hint, Scaled(44, top, 956, top + 44), g_font_hint, g_message.empty() ? kMuted : kAccent,
       DT_LEFT | DT_WORDBREAK);
  Button(dc, KeysResetRect(), Tr(L"По умолчанию", L"Reset defaults"), g_keys_focus == kKeysReset);
  Button(dc, KeysDoneRect(), Tr(L"Готово", L"Done"), g_keys_focus == kKeysDone);
}

void Redraw() { InvalidateRect(g_hwnd, nullptr, FALSE); }

// ---------------------------------------------------------------------------------------------
// Actions

enum class Action { kUp, kDown, kLeft, kRight, kAccept, kBack, kStart };

void Launch() {
  g_launch = true;
  DestroyWindow(g_hwnd);
}

void OpenKeys() {
  g_page = Page::kKeys;
  g_keys_focus = 0;
  g_capture = false;
  g_message.clear();
  Redraw();
}

void CloseKeys() {
  g_page = Page::kMain;
  g_capture = false;
  g_message.clear();
  Redraw();
}

void ChangeMain(int delta) {
  const int item = FocusedItem();
  if (item < 0) return;
  Setting& s = g_settings[item];
  if (IsPageLink(s)) {
    if (delta > 0) OpenKeys();
    return;
  }
  const int n = int(s.options.size());
  s.cur = ((s.cur + delta) % n + n) % n;
  if (IsLauncherLanguage(s)) {
    g_english = s.cur == kEnglish;
    SetWindowTextW(g_hwnd, LauncherTitle());
    if (!SaveLauncherLanguage()) {
      g_message = Tr(L"Не удалось сохранить язык лаунчера.", L"Could not save the launcher language.");
    }
  }
  Redraw();
}

void DoMain(Action a) {
  const auto nav = MainNav();
  const int count = int(nav.size());
  const int first_button = count - kButtons;
  const int item = FocusedItem();
  g_message.clear();
  switch (a) {
    case Action::kUp:
      g_focus = item < 0 ? first_button - 1 : std::max(g_focus - 1, 0);
      break;
    case Action::kDown:  // from the last row straight to ИГРАТЬ
      if (item >= 0) g_focus = g_focus + 1 < first_button ? g_focus + 1 : count - 2;
      break;
    case Action::kLeft:
    case Action::kRight:
      if (item >= 0) {
        ChangeMain(a == Action::kLeft ? -1 : +1);
      } else {
        g_focus = std::clamp(g_focus + (a == Action::kLeft ? -1 : 1), first_button, count - 1);
      }
      break;
    case Action::kAccept:
      if (item >= 0) {
        ChangeMain(+1);
      } else if (item == kPlay) {
        Launch();
      } else {
        DestroyWindow(g_hwnd);
      }
      return;
    case Action::kBack: DestroyWindow(g_hwnd); return;
    case Action::kStart: Launch(); return;
  }
  Redraw();
}

void DoKeys(Action a) {
  g_message.clear();
  int& f = g_keys_focus;
  const bool button = f == kKeysDone || f == kKeysReset;
  switch (a) {
    case Action::kUp:
      if (button) f = kKeysPerColumn - 1;
      else if (f % kKeysPerColumn > 0) --f;
      break;
    case Action::kDown:
      if (button) break;
      if (f % kKeysPerColumn < kKeysPerColumn - 1 && f + 1 < kKeysItems) ++f;
      else f = kKeysDone;
      break;
    case Action::kLeft:
    case Action::kRight:
      if (button) {
        f = f == kKeysDone ? kKeysReset : kKeysDone;
      } else if (f == 0) {
        g_sensitivity = std::clamp(g_sensitivity + (a == Action::kLeft ? -1 : 1), 0, kSensitivityCount - 1);
      } else {
        const int col = f / kKeysPerColumn, row = f % kKeysPerColumn;
        const int other = (1 - col) * kKeysPerColumn + row;
        if (other < kKeysItems && other > 0) f = other;
        else if (other == 0) f = 0;
      }
      break;
    case Action::kAccept:
      if (f == kKeysDone) return CloseKeys();
      if (f == kKeysReset) {
        for (auto& b : g_binds) b.keys = b.def;
        g_sensitivity = kSensitivityDefault;
        g_message = Tr(L"Раскладка сброшена по умолчанию.", L"Default bindings restored.");
      } else if (f == 0) {
        g_sensitivity = (g_sensitivity + 1) % kSensitivityCount;
      } else {
        g_capture = true;
      }
      break;
    case Action::kBack:
    case Action::kStart:
      return CloseKeys();
  }
  Redraw();
}

void Do(Action a) {
  if (g_page == Page::kMain) DoMain(a);
  else DoKeys(a);
}

// Assign a captured key to the focused bind; take it away from any other action.
void AssignKey(UINT vk) {
  g_capture = false;
  if (vk == VK_ESCAPE) {
    Redraw();
    return;
  }
  const std::string name = KeyName(vk);
  if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU || vk == VK_LWIN || vk == VK_RWIN) {
    g_message = Tr(L"Shift, Ctrl, Alt и Win назначить нельзя: рантайм использует их как модификаторы.", L"Shift, Ctrl, Alt and Win are reserved for use as modifiers.");
  } else if (name == "F3" || name == "F4" || name == "F7" || name == "Backtick") {
    g_message = Tr(L"F3, F4, F7 и ` заняты меню игры (отладка, настройки, достижения, консоль).", L"F3, F4, F7 and ` are reserved for in-game menus.");
  } else if (name.empty()) {
    g_message = Tr(L"Эту клавишу игра не поддерживает, выбери другую.", L"The game does not support this key. Choose another.");
  } else {
    Bind& target = g_binds[g_keys_focus - 1];
    std::wstring moved;
    for (auto& b : g_binds) {
      if (&b == &target) continue;
      auto keys = SplitKeys(b.keys);
      auto it = std::find(keys.begin(), keys.end(), name);
      if (it == keys.end()) continue;
      keys.erase(it);
      std::string joined;
      for (const auto& k : keys) joined += (joined.empty() ? "" : ",") + k;
      b.keys = joined;
      moved = b.label.Get();
    }
    target.keys = name;
    if (!moved.empty()) g_message = DisplayKey(name) + Tr(L" снята с действия «", L" was removed from “") + moved + Tr(L"».", L"”.");
  }
  Redraw();
}

// Mouse / touch hit test. Main page: index into MainNav(); keys page: item or button id.
int HitMain(POINT p, bool* left_half) {
  const auto nav = MainNav();
  for (int n = 0; n < int(nav.size()) - kButtons; ++n) {
    RECT r = RowRect(n);
    if (PtInRect(&r, p)) {
      if (left_half) *left_half = p.x < LONG((kValueX0 + 60) * g_scale);
      return n;
    }
  }
  RECT play = PlayRect(), exit = ExitRect();
  if (PtInRect(&play, p)) return int(nav.size()) - 2;
  if (PtInRect(&exit, p)) return int(nav.size()) - 1;
  return -1;
}

int HitKeys(POINT p, bool* left_half) {
  for (int i = 0; i < kKeysItems; ++i) {
    RECT r = KeyRect(i);
    if (PtInRect(&r, p)) {
      if (left_half) *left_half = p.x < r.left + LONG(300 * g_scale);
      return i;
    }
  }
  RECT done = KeysDoneRect(), reset = KeysResetRect();
  if (PtInRect(&done, p)) return kKeysDone;
  if (PtInRect(&reset, p)) return kKeysReset;
  return -1;
}

void OnMouse(UINT msg, POINT p) {
  bool left = false;
  if (g_page == Page::kKeys) {
    if (g_capture) {
      if (msg == WM_LBUTTONDOWN) AssignKey(VK_LBUTTON);
      else if (msg == WM_RBUTTONDOWN) AssignKey(VK_RBUTTON);
      else if (msg == WM_MBUTTONDOWN) AssignKey(VK_MBUTTON);
      return;
    }
    const int hit = HitKeys(p, &left);
    if (hit < 0) return;
    if (hit != g_keys_focus) {
      g_keys_focus = hit;
      g_message.clear();
      Redraw();
    }
    if (msg == WM_LBUTTONDOWN) {
      if (hit == 0) DoKeys(left ? Action::kLeft : Action::kRight);
      else DoKeys(Action::kAccept);
    }
    return;
  }
  const int n = HitMain(p, &left);
  if (n < 0) return;
  if (n != g_focus) {
    g_focus = n;
    g_message.clear();
    Redraw();
  }
  if (msg == WM_LBUTTONDOWN) {
    const int item = FocusedItem();
    g_message.clear();
    if (item >= 0) ChangeMain(left && !IsPageLink(g_settings[item]) ? -1 : +1);
    else DoMain(Action::kAccept);
  }
}

// Gamepad (XInput, loaded at run time; Steam Input exposes the Deck's controls as an XInput pad).
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
XInputGetStateFn g_xinput_get_state;
WORD g_pad_prev = 0;
ULONGLONG g_repeat_at[4] = {};

void PollGamepad() {
  if (!g_xinput_get_state || GetForegroundWindow() != g_hwnd) return;
  WORD buttons = 0;
  for (DWORD user = 0; user < 4; ++user) {
    XINPUT_STATE st = {};
    if (g_xinput_get_state(user, &st) != ERROR_SUCCESS) continue;
    buttons |= st.Gamepad.wButtons;
    constexpr SHORT kDead = 16000;
    if (st.Gamepad.sThumbLY > kDead) buttons |= XINPUT_GAMEPAD_DPAD_UP;
    if (st.Gamepad.sThumbLY < -kDead) buttons |= XINPUT_GAMEPAD_DPAD_DOWN;
    if (st.Gamepad.sThumbLX < -kDead) buttons |= XINPUT_GAMEPAD_DPAD_LEFT;
    if (st.Gamepad.sThumbLX > kDead) buttons |= XINPUT_GAMEPAD_DPAD_RIGHT;
  }
  const WORD pressed = buttons & ~g_pad_prev;
  g_pad_prev = buttons;
  if (g_capture) {  // a key is expected from the keyboard; B cancels
    if (pressed & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_BACK)) AssignKey(VK_ESCAPE);
    return;
  }
  const ULONGLONG now = GetTickCount64();
  const struct { WORD bit; Action action; } dirs[4] = {
      {XINPUT_GAMEPAD_DPAD_UP, Action::kUp}, {XINPUT_GAMEPAD_DPAD_DOWN, Action::kDown},
      {XINPUT_GAMEPAD_DPAD_LEFT, Action::kLeft}, {XINPUT_GAMEPAD_DPAD_RIGHT, Action::kRight}};
  for (int i = 0; i < 4; ++i) {
    if (pressed & dirs[i].bit) {
      Do(dirs[i].action);
      g_repeat_at[i] = now + 400;
    } else if ((buttons & dirs[i].bit) && now >= g_repeat_at[i]) {
      Do(dirs[i].action);
      g_repeat_at[i] = now + 130;
    }
  }
  if (!IsWindow(g_hwnd)) return;
  if (pressed & XINPUT_GAMEPAD_A) Do(Action::kAccept);
  else if (pressed & XINPUT_GAMEPAD_START) Do(Action::kStart);
  else if (pressed & XINPUT_GAMEPAD_B) Do(Action::kBack);
}

void UpdateScale() {
  RECT c;
  GetClientRect(g_hwnd, &c);
  g_scale = std::min(float(c.right) / kDesignW, float(c.bottom) / kDesignH);
  if (g_scale <= 0.0f) g_scale = 1.0f;
  RebuildFonts();
}

POINT DesignOrigin() {
  RECT c;
  GetClientRect(g_hwnd, &c);
  return {(c.right - int(kDesignW * g_scale)) / 2, (c.bottom - int(kDesignH * g_scale)) / 2};
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  g_hwnd = hwnd;  // WM_SIZE etc. arrive before CreateWindowExW returns
  switch (msg) {
    case WM_SIZE:
      UpdateScale();
      Redraw();
      return 0;
    case WM_ERASEBKGND:
      return 1;
    case WM_PAINT: {
      PAINTSTRUCT ps;
      HDC dc = BeginPaint(hwnd, &ps);
      RECT c;
      GetClientRect(hwnd, &c);
      HDC mem = CreateCompatibleDC(dc);
      HBITMAP bmp = CreateCompatibleBitmap(dc, c.right, c.bottom);
      HGDIOBJ old = SelectObject(mem, bmp);
      if (HBITMAP bg = BackgroundBitmap(dc, c.right, c.bottom)) {
        HDC src = CreateCompatibleDC(dc);
        HGDIOBJ old_src = SelectObject(src, bg);
        BitBlt(mem, 0, 0, c.right, c.bottom, src, 0, 0, SRCCOPY);
        SelectObject(src, old_src);
        DeleteDC(src);
      } else {
        Fill(mem, c, kBg);
      }
      SetBkMode(mem, TRANSPARENT);
      const POINT o = DesignOrigin();  // center the scaled design area
      SetViewportOrgEx(mem, o.x, o.y, nullptr);
      if (g_page == Page::kMain) PaintMain(mem);
      else PaintKeys(mem);
      SetViewportOrgEx(mem, 0, 0, nullptr);
      BitBlt(dc, 0, 0, c.right, c.bottom, mem, 0, 0, SRCCOPY);
      SelectObject(mem, old);
      DeleteObject(bmp);
      DeleteDC(mem);
      EndPaint(hwnd, &ps);
      return 0;
    }
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN:
      if (g_capture) {
        // Ignore auto-repeat: holding the Enter that started the capture must not bind Enter.
        if (!(lp & (1 << 30))) AssignKey(UINT(wp));
        return 0;
      }
      switch (wp) {
        case VK_UP: Do(Action::kUp); break;
        case VK_DOWN: Do(Action::kDown); break;
        case VK_LEFT: Do(Action::kLeft); break;
        case VK_RIGHT: Do(Action::kRight); break;
        case VK_RETURN: case VK_SPACE: Do(Action::kAccept); break;
        case VK_ESCAPE: Do(Action::kBack); break;
        default:
          if (msg == WM_SYSKEYDOWN) return DefWindowProcW(hwnd, msg, wp, lp);  // Alt+F4 etc.
      }
      return 0;
    case WM_SYSCHAR:
      if (g_capture) return 0;  // no beep / menu for Alt+key while capturing
      break;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN: {
      // Windows also sends WM_MOUSEMOVE when the cursor merely rests over the window (window
      // shown, focus changes); only a real move may take the focus from the keyboard / gamepad.
      static POINT last = {-100000, -100000};
      const POINT now = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      if (msg == WM_MOUSEMOVE) {
        const bool first = last.x == -100000;
        const bool moved = std::abs(now.x - last.x) + std::abs(now.y - last.y) > 3;
        if (first || moved) last = now;
        if (first || !moved) return 0;
      }
      const POINT o = DesignOrigin();
      OnMouse(msg, {GET_X_LPARAM(lp) - o.x, GET_Y_LPARAM(lp) - o.y});
      return 0;
    }
    case WM_TIMER:
      PollGamepad();
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

// Everything after the program name, passed through to foobar.exe.
std::wstring PassThroughArgs() {
  const wchar_t* cmd = GetCommandLineW();
  if (*cmd == L'"') {
    ++cmd;
    while (*cmd && *cmd != L'"') ++cmd;
    if (*cmd) ++cmd;
  } else {
    while (*cmd && *cmd != L' ' && *cmd != L'\t') ++cmd;
  }
  return cmd;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
  if (auto set_ctx = reinterpret_cast<BOOL(WINAPI*)(HANDLE)>(
          GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetProcessDpiAwarenessContext"))) {
    set_ctx(reinterpret_cast<HANDLE>(-4));  // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
  }
  // TF3_FORCE_WINE_FIXES=1 shows the Proton layout on Windows (testing).
  g_wine = GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version") != nullptr ||
           GetEnvironmentVariableW(L"TF3_FORCE_WINE_FIXES", nullptr, 0) > 0;

  wchar_t self[MAX_PATH * 4];
  GetModuleFileNameW(nullptr, self, DWORD(std::size(self)));
  g_dir = fs::path(self).parent_path();
  LoadLauncherLanguage();
  if (!fs::exists(GameExe())) {
    MessageBoxW(nullptr, Tr(L"foobar.exe не найден рядом с лаунчером.", L"Place foobar.exe in the same folder as the launcher."), L"TF3 Launcher", MB_ICONERROR);
    return 1;
  }
  LoadSettings();
  LoadBackground(g_dir);
  LoadFonts(g_dir);
  g_focus = int(MainNav().size()) - 2;  // start on ИГРАТЬ: one press of A starts the game

  for (const wchar_t* dll : {L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll"}) {
    if (HMODULE m = LoadLibraryW(dll)) {
      g_xinput_get_state = reinterpret_cast<XInputGetStateFn>(GetProcAddress(m, "XInputGetState"));
      if (g_xinput_get_state) break;
    }
  }

  WNDCLASSEXW wc = {sizeof(wc)};
  wc.lpfnWndProc = WndProc;
  wc.hInstance = inst;
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = ExtractIconW(inst, GameExe().c_str(), 0);
  if (!wc.hIcon || wc.hIcon == reinterpret_cast<HICON>(1)) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wc.lpszClassName = L"TF3Launcher";
  RegisterClassExW(&wc);

  // Windows: a normal window. Proton (Steam Deck): borderless full screen, gamescope shows it
  // like a game.
  MONITORINFO mi = {sizeof(mi)};
  GetMonitorInfoW(MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY), &mi);
  DWORD style;
  RECT r;
  if (g_wine) {
    style = WS_POPUP;
    r = mi.rcMonitor;
  } else {
    style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_THICKFRAME | WS_MAXIMIZEBOX;
    const UINT dpi = GetDpiForSystem();
    const RECT& wa = mi.rcWork;
    int w = std::min<int>(MulDiv(kDesignW, dpi, 96), (wa.right - wa.left) * 9 / 10);
    int h = std::min<int>(MulDiv(kDesignH, dpi, 96), (wa.bottom - wa.top) * 9 / 10);
    RECT want = {0, 0, w, h};
    AdjustWindowRectEx(&want, style, FALSE, 0);
    w = want.right - want.left;
    h = want.bottom - want.top;
    r = {wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - h) / 2, 0, 0};
    r.right = r.left + w;
    r.bottom = r.top + h;
  }
  g_hwnd = CreateWindowExW(0, wc.lpszClassName, LauncherTitle(), style,
                           r.left, r.top, r.right - r.left, r.bottom - r.top, nullptr, nullptr,
                           inst, nullptr);
  UpdateScale();
  ShowWindow(g_hwnd, g_wine ? SW_SHOW : show);
  SetForegroundWindow(g_hwnd);
  SetTimer(g_hwnd, 1, 16, nullptr);

  MSG msg;
  while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
  if (!g_launch) return 0;

  if (!SaveSettings()) {
    MessageBoxW(nullptr, Tr(L"Не удалось записать foobar.toml.", L"Could not save foobar.toml."), L"TF3 Launcher", MB_ICONWARNING);
  }
  std::wstring cmd = L"\"" + GameExe().wstring() + L"\"" + PassThroughArgs();
  STARTUPINFOW si = {sizeof(si)};
  PROCESS_INFORMATION pi = {};
  if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, 0, nullptr,
                      g_dir.c_str(), &si, &pi)) {
    MessageBoxW(nullptr, Tr(L"Не удалось запустить foobar.exe.", L"Could not start foobar.exe."), L"TF3 Launcher", MB_ICONERROR);
    return 1;
  }
  // Stay alive (hidden) while the game runs, so Steam sees the game as running.
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return int(code);
}

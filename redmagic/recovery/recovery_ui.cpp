/*
 * RedMagic's look for recovery and fastbootd: a plain list with icons, touch, device information and the log.
 * The logo and the fonts (rm_*.png, loop*.png, ...) are made from the firmware's own files when the image is packed.
 */
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <android-base/file.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>
#include <android-base/unique_fd.h>

#include "minui/minui.h"
#include "recovery_ui/device.h"
#include "recovery_ui/screen_ui.h"

using android::base::GetProperty;
using std::string;
using std::vector;

namespace {

constexpr int kSide = 60;         // left and right margin of text
constexpr int kEdge = 28;         // left and right margin of the highlight
constexpr int kTitleY = 140;
constexpr int kInfoY = 236;       // line with system, device and slot
constexpr int kMenuY = 340;       // first row without headers
constexpr int kTile = 112, kPitch = 116;
constexpr int kBottom = 2400;
constexpr int kLogMin = 300;      // room that stays free for messages below a long menu
constexpr int kAnimY = 780;       // the logo while data is erased or an update is installed
constexpr int kAnimTextY = 1240, kAnimBarY = 1360;
constexpr int kBackY = kBottom - kTile;  // "Back" row of the log viewer
constexpr int kTouchKey = 0x10000;  // key code of a touched tile: kTouchKey + index

struct Colour { uint8_t r, g, b, a; };
constexpr Colour kBlack{ 0, 0, 0, 255 }, kWhite{ 255, 255, 255, 255 }, kText{ 214, 214, 219, 255 }, kDim{ 140, 140, 148, 255 },
    kAccent{ 232, 48, 66, 255 }, kSelected{ 36, 36, 40, 255 }, kLine{ 38, 38, 42, 255 };

// The picture is composed in normal memory and copied to the display at the end: display memory is uncached, and minui's own
// fill and text functions read every pixel back from it (0.7 s for a menu instead of a few ms).
class Canvas {
 public:
  bool Init(int w, int h) {
    s_ = GRSurface::Create(w, h, w * 4, 4);
    bgr_ = gr_pixel_format() == PixelFormat::ARGB || gr_pixel_format() == PixelFormat::BGRA;
    return s_ != nullptr;
  }
  int width() const { return s_->width; }
  int height() const { return s_->height; }
  void Fill(int x, int y, int w, int h, Colour c) {
    int x1 = std::min(x + w, width()), y1 = std::min(y + h, height());
    x = std::max(x, 0); y = std::max(y, 0);
    if (x >= x1) return;
    for (; y < y1; y++) std::fill(Row(y) + x, Row(y) + x1, Pack(c.r, c.g, c.b));
  }
  // Draws |c| through a mask (8 bit), a glyph or an icon.
  void Mask(const GRSurface* m, int x, int y, Colour c) {
    int x0 = std::max(0, -x), x1 = std::min<int>(m->width, width() - x), y1 = std::min<int>(m->height, height() - y);
    const uint32_t full = Pack(c.r, c.g, c.b);
    for (int j = std::max(0, -y); j < y1; j++) {
      const uint8_t* a = m->data() + j * m->row_bytes;
      uint32_t* p = Row(y + j) + x;
      for (int i = x0; i < x1; i++) p[i] = Blend(p[i], full, a[i]);
    }
  }
  // A box with round corners; it has to be inside the picture.
  void Round(int x, int y, int w, int h, int radius, Colour c) {
    radius = std::min({ radius, w / 2, h / 2 });
    Fill(x, y + radius, w, h - 2 * radius, c);
    const uint32_t full = Pack(c.r, c.g, c.b);
    for (int j = 0; j < radius; j++) {
      Fill(x + radius, y + j, w - 2 * radius, 1, c);
      Fill(x + radius, y + h - 1 - j, w - 2 * radius, 1, c);
      for (int i = 0; i < radius; i++) {
        float d = radius + .5f - std::hypot(radius - i - .5f, radius - j - .5f);  // how much of the pixel is inside
        uint8_t a = static_cast<uint8_t>(std::clamp(d, 0.f, 1.f) * 255);
        for (int row : { y + j, y + h - 1 - j }) {
          for (int col : { x + i, x + w - 1 - i }) Row(row)[col] = Blend(Row(row)[col], full, a);
        }
      }
    }
  }
  void Show() const { gr_blit(s_.get(), 0, 0, s_->width, s_->height, 0, 0); }

 private:
  static uint32_t Blend(uint32_t d, uint32_t c, uint8_t a) {
    if (a == 0) return d;
    if (a == 255) return c;
    uint32_t k = a + (a >> 7);  // two channels at a time
    return ((((c & 0xff00ff) * k + (d & 0xff00ff) * (256 - k)) >> 8) & 0xff00ff) |
           (((c >> 8 & 0xff) * k + (d >> 8 & 0xff) * (256 - k)) & 0xff00) | 0xff000000;
  }
  uint32_t* Row(int y) { return reinterpret_cast<uint32_t*>(s_->data() + y * s_->row_bytes); }
  uint32_t Pack(uint8_t r, uint8_t g, uint8_t b) const { return (bgr_ ? r << 16 | b : b << 16 | r) | g << 8 | 0xff000000u; }
  std::unique_ptr<GRSurface> s_;
  bool bgr_ = false;
};
Canvas g_canvas;

void Fill(int x, int y, int w, int h, Colour c) { g_canvas.Fill(x, y, w, h, c); }
class Font {
 public:
  bool Load(const char* name) {
    GRSurface* s = nullptr;
    if (res_create_alpha_surface(name, &s) < 0) return false;
    std::unique_ptr<GRSurface> sheet(s);
    size_t cell = sheet->width / 95;
    height_ = sheet->height - 1;
    for (int c = 0; c < 95; c++) {
      const uint8_t* p = sheet->data() + c * cell;
      advance_[c] = p[0];
      size_t w = std::clamp<size_t>(p[1], 1, cell);
      glyph_[c] = GRSurface::Create(w, height_, w, 1);
      if (!glyph_[c]) return false;
      for (int y = 0; y < height_; y++) memcpy(glyph_[c]->data() + y * w, p + (y + 1) * sheet->row_bytes, w);
    }
    ok_ = true;
    return true;
  }
  // Recovery's own font: 96 characters of the same width, the lower half is bold.
  bool LoadFixed(const char* name) {
    GRSurface* s = nullptr;
    if (res_create_alpha_surface(name, &s) < 0) return false;
    std::unique_ptr<GRSurface> sheet(s);
    size_t w = sheet->width / 96;
    height_ = sheet->height / 2;
    pad_ = 0;
    for (int c = 0; c < 95; c++) {
      advance_[c] = w;
      glyph_[c] = GRSurface::Create(w, height_, w, 1);
      if (!glyph_[c]) return false;
      for (int y = 0; y < height_; y++) memcpy(glyph_[c]->data() + y * w, sheet->data() + y * sheet->row_bytes + c * w, w);
    }
    ok_ = true;
    return true;
  }
  int Height() const { return height_; }
  int Width(const string& s) const {
    int w = 0;
    for (unsigned char c : s) w += advance_[Index(c)];
    return w;
  }
  int Draw(int x, int y, const string& s, Colour c) const {
    if (!ok_) return x;
    for (unsigned char ch : s) {
      int i = Index(ch);
      if (ch != ' ') g_canvas.Mask(glyph_[i].get(), x - pad_, y, c);
      x += advance_[i];
    }
    return x;
  }
  string Fit(string s, int w) const {
    if (Width(s) <= w) return s;
    while (!s.empty() && Width(s + "...") > w) s.pop_back();
    return s + "...";
  }
  vector<string> Wrap(const string& s, int w) const {
    vector<string> out;
    string line;
    for (const string& word : android::base::Split(s, " ")) {
      if (word.empty()) continue;
      string next = line.empty() ? word : line + " " + word;
      if (!line.empty() && Width(next) > w) { out.push_back(line); next = word; }
      line = next;
    }
    if (!line.empty()) out.push_back(Fit(line, w));
    return out;
  }

 private:
  int pad_ = 4;  // make-assets.py: font()
  static int Index(unsigned char c) { return c < 32 || c > 126 ? '?' - 32 : c - 32; }
  bool ok_ = false;
  int height_ = 0;
  int advance_[95] = {};
  std::unique_ptr<GRSurface> glyph_[95];
};

enum IconId { REBOOT_ICON, BOOTLOADER, WRENCH, BOLT, UPDATE, SDCARD, TRASH, DISK, LOG_ICON, POWER, BACK, CHEVRON, WARNING, ICONS };

IconId IconFor(const string& s) {
  struct { const char* word; IconId icon; } static const kIcons[] = {
    { "bootloader", BOOTLOADER }, { "factory", TRASH }, { "wipe", TRASH }, { "erase", TRASH }, { "format", TRASH },
    { "enter recovery", WRENCH }, { "to recovery", WRENCH }, { "fastboot", BOLT }, { "adb", UPDATE }, { "sd card", SDCARD },
    { "sideload", UPDATE }, { "reboot", REBOOT_ICON }, { "try again", REBOOT_ICON }, { "mount", DISK }, { "log", LOG_ICON }, { "kmsg", LOG_ICON },
    { "power off", POWER }, { "cancel", BACK }, { "back", BACK }, { "no", BACK }, { "yes", WARNING }, { "rescue", WRENCH },
  };
  string l = android::base::Trim(s);
  std::transform(l.begin(), l.end(), l.begin(), ::tolower);
  for (const auto& e : kIcons) {
    string w = e.word;
    // Short words ("no", "yes") only as the whole answer or its start.
    if (w.size() <= 3 && w != "adb" && w != "log" ? l == w || android::base::StartsWith(l, w + " ") || android::base::StartsWith(l, w + ",")
                                                 : l.find(w) != string::npos) return e.icon;
  }
  return CHEVRON;
}

class TileMenu : public Menu {
 public:
  TileMenu(const vector<string>& headers, const vector<string>& items, size_t selection, const DrawInterface& draw)
      : Menu(std::min(selection, items.empty() ? 0 : items.size() - 1), draw), headers_(headers), items_(items) {}
  int Select(int sel) override {
    int n = items_.size();
    selection_ = sel < 0 ? n - 1 : sel >= n ? 0 : sel;
    return selection_;
  }
  // The screen draws the menu itself.
  int DrawHeader(int, int) const override { return 0; }
  int DrawItems(int, int, int, bool) const override { return 0; }

  const vector<string> headers_, items_;
  // Set while drawing, for scrolling and touch.
  int first = 0, shown = 0, top = 0;
};

}  // namespace

class RedMagicUI : public ScreenRecoveryUI {
 public:
  RedMagicUI() {
    // Swipes of the base class would press "power"; touch is handled here.
    touch_screen_allowed_ = false;
  }
  ~RedMagicUI() override {
    stop_ = true;
    if (touch_thread_.joinable()) touch_thread_.join();
  }

  bool Init(const string& locale) override {
    title_.Load("rm_title"); item_.Load("rm_item"); body_.Load("rm_text"); mono_.LoadFixed("font");
    if (!ScreenRecoveryUI::Init(locale)) return false;
    // After the graphics are ready: these need the display's pixel format and size.
    std::lock_guard<std::mutex> lg(updateMutex);
    if (!canvas_ok_ && !(canvas_ok_ = g_canvas.Init(ScreenWidth(), ScreenHeight()))) return false;
    GRSurface* s = nullptr;
    if (res_create_alpha_surface("rm_logo", &s) >= 0) logo_.reset(s);
    if (res_create_alpha_surface("rm_icons", &s) >= 0) {
      std::unique_ptr<GRSurface> sheet(s);
      size_t n = sheet->height;
      for (size_t i = 0; i < ICONS && (i + 1) * n <= sheet->width; i++) {
        icon_[i] = GRSurface::Create(n, n, n, 1);
        for (size_t y = 0; icon_[i] && y < n; y++) memcpy(icon_[i]->data() + y * n, sheet->data() + y * sheet->row_bytes + i * n, n);
      }
    }
    touch_thread_ = std::thread(&RedMagicUI::TouchLoop, this);
    return true;
  }

  // Someone who starts recovery by hand wants the menu, not a "No command" picture that hides it behind a key combination.
  void SetBackground(Icon icon) override {
    ScreenRecoveryUI::SetBackground(icon);
    if (icon == NO_COMMAND && !IsTextVisible()) ShowText(true);
  }

  using ScreenRecoveryUI::ShowMenu;

 protected:
  bool InitTextParams() override {
    if (gr_sys_font() == nullptr) return false;
    gr_font_size(gr_sys_font(), &char_width_, &char_height_);
    // The log viewer fills the screen between the information line and "Back".
    text_rows_ = std::max(8, (kBackY - 24 - kMenuY) / LineHeight());
    text_cols_ = std::max(20, LogColumns());
    return true;
  }

  std::unique_ptr<Menu> CreateMenu(const vector<string>& headers, const vector<string>& items, size_t selection) const override {
    if (items.empty()) return nullptr;
    return std::make_unique<TileMenu>(headers, items, selection, *this);
  }
  std::unique_ptr<Menu> CreateMenu(const GRSurface*, const vector<const GRSurface*>&, const vector<string>& headers,
                                   const vector<string>& items, size_t selection) const override {
    return CreateMenu(headers, items, selection);
  }

  // The base class's loop, with touched tiles added.
  size_t ShowMenu(std::unique_ptr<Menu>&& menu, bool menu_only, const std::function<int(int, bool)>& key_handler) override {
    FlushKeys();
    if (IsKeyInterrupted()) return static_cast<size_t>(KeyError::INTERRUPTED);
    if (!menu) return 0;
    {
      std::lock_guard<std::mutex> lg(updateMutex);
      menu_ = std::move(menu);
      battery_ = ReadBattery();
      update_screen_locked();
    }
    int chosen = -1;
    while (chosen < 0) {
      int key = WaitKey();
      if (key == static_cast<int>(KeyError::INTERRUPTED)) return static_cast<size_t>(KeyError::INTERRUPTED);
      if (key == static_cast<int>(KeyError::TIMED_OUT)) {
        if (WasTextEverVisible()) continue;
        CloseMenu();
        return static_cast<size_t>(KeyError::TIMED_OUT);
      }
      if (key >= kTouchKey) {
        size_t i = key - kTouchKey;
        if (i < static_cast<TileMenu*>(menu_.get())->items_.size()) {
          SelectMenu(i);
          chosen = i;
        }
        continue;
      }
      int action = key_handler(key, IsTextVisible());
      int selected = menu_->selection();
      if (action == Device::kHighlightUp) {
        SelectMenu(selected - 1);
      } else if (action == Device::kHighlightDown) {
        SelectMenu(selected + 1);
      } else if (action == Device::kInvokeItem) {
        chosen = selected;
      } else if (action == Device::kDoSideload) {
        chosen = Device::kDoSideload;
        break;
      } else if (action >= 0 && !menu_only) {
        chosen = action;
      }
    }
    CloseMenu();
    return chosen;
  }

  void draw_background_locked() override {
    pagesIdentical = false;
    gr_color(0, 0, 0, 255);
    gr_clear();
    if (current_icon_ == NONE) return;
    const GRSurface* text = GetCurrentText();
    if (text != nullptr) {
      gr_color(kText.r, kText.g, kText.b, 255);
      DrawTextIcon((ScreenWidth() - static_cast<int>(gr_get_width(text))) / 2, kAnimTextY, text);
    }
  }

  void draw_screen_locked() override {
    if (!show_text || !canvas_ok_) {
      draw_background_locked();
      draw_foreground_locked();
      return;
    }
    Fill(0, 0, ScreenWidth(), ScreenHeight(), kBlack);
    DrawPage();
    g_canvas.Show();
  }

  int GetAnimationBaseline() const override { return kAnimY; }
  int GetTextBaseline() const override { return kAnimTextY; }
  int GetProgressBaseline() const override { return kAnimBarY; }

 private:
  void DrawPage() {
    int y = DrawTop();
    if (text_ != nullptr && text_ == file_viewer_text_ && !menu_) {
      DrawLog(kMenuY, text_rows_);
      DrawRow(kBackY, BACK, "Back", true);
      return;
    }
    if (menu_) y = DrawMenu(y);
    y = DrawProgress(y);
    DrawMessages(y);
  }

  int LineHeight() const { return char_height_ + 4; }
  int LogColumns() const { return (ScreenWidth() - 2 * kSide) / char_width_; }

  void DrawIcon(IconId id, int x, int y, Colour c) const {
    if (icon_[id]) g_canvas.Mask(icon_[id].get(), x, y, c);
  }

  void DrawRow(int y, IconId icon, const string& label, bool on) const {
    if (on) g_canvas.Round(kEdge, y, ScreenWidth() - 2 * kEdge, kTile, 30, kSelected);
    DrawIcon(icon, kSide, y + (kTile - 48) / 2, on ? kAccent : kDim);
    item_.Draw(kSide + 84, y + (kTile - item_.Height()) / 2, item_.Fit(label, ScreenWidth() - 2 * kSide - 84), on ? kWhite : kText);
  }

  void CloseMenu() {
    std::lock_guard<std::mutex> lg(updateMutex);
    menu_.reset();
    update_screen_locked();
  }

  static string ReadBattery() {
    string s;
    if (!android::base::ReadFileToString("/sys/class/power_supply/battery/capacity", &s)) return "";
    s = android::base::Trim(s);
    return s.empty() || s.size() > 3 ? "" : s + "%";
  }

  // Title and device information. Returns where the content starts.
  int DrawTop() const {
    int right = ScreenWidth() - kSide;
    title_.Draw(kSide, kTitleY, fastbootd_logo_enabled_ ? "Fastbootd" : "Recovery", kWhite);
    if (logo_) g_canvas.Mask(logo_.get(), right - static_cast<int>(logo_->width), kTitleY + 4, kAccent);

    string slot = GetProperty("ro.boot.slot_suffix", "");
    if (!slot.empty()) slot = string("Slot ") + static_cast<char>(toupper(slot.back()));
    if (!fastbootd_logo_enabled_) {
      string info = "RedMagic OS 12  /  Moto g200 5G";
      if (!slot.empty()) info += "  /  " + slot;
      if (!battery_.empty()) info += "  /  " + battery_;
      body_.Draw(kSide, kInfoY, info, kDim);
      return kMenuY;
    }
    // "Bootloader version - MBM-3.0-..." and so on, from the fastboot screen.
    int y = kInfoY;
    vector<std::pair<string, string>> rows;
    for (const string& l : title_lines_) {
      size_t p = l.find(" - ");
      if (p != string::npos && p + 3 < l.size()) rows.emplace_back(l.substr(0, p), l.substr(p + 3));
    }
    if (!slot.empty()) rows.emplace_back("Active slot", slot.substr(5));
    for (const auto& [name, value] : rows) {
      body_.Draw(kSide, y, name, kDim);
      body_.Draw(kSide + 330, y, body_.Fit(value, right - kSide - 330), kText);
      y += 50;
    }
    return y + 40;
  }

  int DrawMenu(int y) {
    auto* m = static_cast<TileMenu*>(menu_.get());
    bool lead = true, any = false;
    for (const string& h : m->headers_) {
      const Font& f = lead ? item_ : body_;
      for (const string& l : f.Wrap(h, ScreenWidth() - 2 * kSide)) {
        f.Draw(kSide, y, l, lead ? kWhite : kAccent);
        y += f.Height();
        any = true;
      }
      lead = lead && !any;
    }
    if (any) y += 28;

    int n = m->items_.size(), sel = m->selection();
    int room = std::max(1, (kBottom - kLogMin - y) / kPitch);
    m->shown = std::min(n, room);
    m->top = y;
    m->first = std::clamp(m->first, std::max(0, sel - m->shown + 1), std::max(0, std::min(sel, n - m->shown)));
    for (int i = m->first; i < m->first + m->shown; i++, y += kPitch) {
      const string label = android::base::Trim(m->items_[i]);
      DrawRow(y, IconFor(label), label, i == sel);
    }
    if (m->shown < n) {  // where we are in a long list
      int h = m->shown * kPitch - (kPitch - kTile), bar = std::max(40, h * m->shown / n);
      g_canvas.Round(ScreenWidth() - 16, m->top + (h - bar) * m->first / (n - m->shown), 6, bar, 3, Colour{ 90, 90, 98, 255 });
    }
    return y + 24;
  }

  int DrawProgress(int y) const {
    if (progressBarType != DETERMINATE) return y;
    float p = std::clamp(progressScopeStart + progress * progressScopeSize, 0.f, 1.f);
    int width = ScreenWidth() - 2 * kSide, bar = width - 130;
    g_canvas.Round(kSide, y + 24, bar, 8, 4, kLine);
    int done = static_cast<int>(bar * p);
    if (done >= 8) g_canvas.Round(kSide, y + 24, done, 8, 4, kAccent);
    string s = std::to_string(static_cast<int>(p * 100 + .5f)) + "%";
    body_.Draw(kSide + width - body_.Width(s), y + 28 - body_.Height() / 2, s, kText);
    return y + 76;
  }

  void DrawMessages(int y) const {
    int rows = (kBottom - (y + 30)) / LineHeight();
    bool empty = true;
    for (size_t i = 0; text_ != nullptr && i < text_rows_; i++) empty = empty && text_[i][0] == '\0';
    if (rows < 1 || empty) return;
    if (menu_) Fill(kSide, y, ScreenWidth() - 2 * kSide, 2, kLine);
    DrawLog(y + 30, rows);
  }

  // The newest |rows| lines of text; fewer lines start at the top.
  void DrawLog(int y, int rows) const {
    if (text_ == nullptr) return;
    int total = text_rows_, last = text_row_;
    rows = std::min(rows, total);
    vector<const char*> lines;
    for (int i = 0; i < rows; i++) lines.push_back(text_[((last - i) % total + total) % total]);
    while (!lines.empty() && lines.back()[0] == '\0') lines.pop_back();
    if (text_ != file_viewer_text_) while (!lines.empty() && lines.front()[0] == '\0') lines.erase(lines.begin());
    for (auto it = lines.rbegin(); it != lines.rend(); ++it, y += LineHeight()) {
      string l = string(*it).substr(0, LogColumns());
      bool bad = false;
      for (const char* w : { "] E:", "Error", "ERROR", "ailed" }) bad = bad || l.find(w) != string::npos;
      bad = bad || android::base::StartsWith(l, "E:");
      mono_.Draw(kSide, y, l, bad ? kAccent : Colour{ 160, 160, 168, 255 });
    }
  }

  // ---- touch ----

  // The touchscreen can appear late: its firmware is loaded after recovery has started.
  static android::base::unique_fd OpenTouch(int* max_x, int* max_y) {
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir("/dev/input"), closedir);
    if (!dir) return {};
    while (dirent* de = readdir(dir.get())) {
      if (strncmp(de->d_name, "event", 5) != 0) continue;
      android::base::unique_fd fd(openat(dirfd(dir.get()), de->d_name, O_RDONLY | O_CLOEXEC | O_NONBLOCK));
      input_absinfo x{}, y{};
      if (fd >= 0 && ioctl(fd.get(), EVIOCGABS(ABS_MT_POSITION_X), &x) == 0 && x.maximum > 0 &&
          ioctl(fd.get(), EVIOCGABS(ABS_MT_POSITION_Y), &y) == 0 && y.maximum > 0) {
        *max_x = x.maximum; *max_y = y.maximum;
        return fd;
      }
    }
    return {};
  }

  void TouchLoop() {
    while (!stop_) {
      int mx = 0, my = 0;
      android::base::unique_fd fd = OpenTouch(&mx, &my);
      if (fd < 0) { usleep(500000); continue; }
      int slot = 0, x = 0, y = 0;
      bool down = false, was = false;
      while (!stop_) {
        pollfd p{ fd.get(), POLLIN, 0 };
        int r = TEMP_FAILURE_RETRY(poll(&p, 1, 500));
        if (r == 0) continue;
        input_event ev;
        if (r < 0 || read(fd.get(), &ev, sizeof(ev)) != sizeof(ev)) break;  // gone: look for it again
        if (ev.type == EV_ABS) {
          if (ev.code == ABS_MT_SLOT) slot = ev.value;
          if (slot != 0) continue;
          if (ev.code == ABS_MT_POSITION_X) x = ev.value;
          if (ev.code == ABS_MT_POSITION_Y) y = ev.value;
          if (ev.code == ABS_MT_TRACKING_ID) down = ev.value >= 0;
        } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
          down = false;
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
          int sx = static_cast<int64_t>(x) * ScreenWidth() / (mx + 1), sy = static_cast<int64_t>(y) * ScreenHeight() / (my + 1);
          if (down && !was) OnDown(sx, sy);
          else if (down) OnMove(sy);
          else if (was) OnUp(sx, sy);
          was = down;
        }
      }
    }
  }

 protected:
  int TileAt(int x, int y) const {
    auto* m = static_cast<TileMenu*>(menu_.get());
    if (!m || !show_text || x < kEdge || x >= ScreenWidth() - kEdge || y < m->top) return -1;
    int i = (y - m->top) / kPitch;
    return i < m->shown && (y - m->top) % kPitch < kTile ? m->first + i : -1;
  }

  void OnDown(int x, int y) {
    std::lock_guard<std::mutex> lg(updateMutex);
    start_y_ = y; drag_ = false;
    pressed_ = TileAt(x, y);
    pressed_menu_ = menu_.get();
    if (pressed_ >= 0 && pressed_ != static_cast<int>(menu_->selection())) {
      menu_->Select(pressed_);
      update_screen_locked();
    }
  }

  void OnMove(int y) {
    if (!drag_ && std::abs(y - start_y_) < 40) return;
    drag_ = true;
    std::lock_guard<std::mutex> lg(updateMutex);
    auto* m = static_cast<TileMenu*>(menu_.get());
    int n = m ? m->items_.size() : 0;
    if (!m || m->shown >= n) return;
    int step = (start_y_ - y) / kPitch;
    if (step == 0) return;
    start_y_ -= step * kPitch;
    int first = std::clamp(m->first + step, 0, n - m->shown);
    if (first == m->first) return;
    m->first = first;
    m->Select(std::clamp(static_cast<int>(m->selection()), first, first + m->shown - 1));
    update_screen_locked();
  }

  void OnUp(int x, int y) {
    int key = -1;
    {
      std::lock_guard<std::mutex> lg(updateMutex);
      if (!show_text) return;
      if (menu_) {
        // Only the tile (and the menu) on which the finger went down counts.
        if (!drag_ && pressed_ >= 0 && menu_.get() == pressed_menu_ && TileAt(x, y) == pressed_) key = kTouchKey + pressed_;
      } else if (text_ == file_viewer_text_) {
        if (drag_) key = y < start_y_ ? KEY_DOWN : KEY_UP;
        else if (y >= kBackY - 20) key = KEY_ENTER;
      }
    }
    if (key >= 0) EnqueueKey(key);
  }

 private:
  Font title_, item_, body_, mono_;
  bool canvas_ok_ = false;
  std::unique_ptr<GRSurface> logo_, icon_[ICONS];
  string battery_;
  std::thread touch_thread_;
  std::atomic<bool> stop_{ false };
  int start_y_ = 0, pressed_ = -1;
  bool drag_ = false;
  const Menu* pressed_menu_ = nullptr;
};

Device* make_device() {
  return new Device(new RedMagicUI);
}

// filer: XinOS ファイルマネージャ。 使い方: filer [ディレクトリ]  (既定 /home)
// 操作: Ctrl+クリックで選択を追加 / Shift+クリックで範囲選択 / Ctrl+A 全選択
//       ドラッグ&ドロップでフォルダへ移動・別の Files ウィンドウへ移動・ゴミ箱アイコンへ捨てる
//       Ctrl+C コピー / Ctrl+X 切り取り / Ctrl+V 貼り付け(フォルダも中身ごと)
//       クリックで選択 / ダブルクリックまたは Enter で開く / ↑↓ で移動 / Backspace で親へ
//       Delete でゴミ箱へ / N 新しいフォルダ / F2 または R 名前変更 / ゴミ箱内では Restore・Empty ボタン
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <cerrno>
#include "../syscall.h"

namespace {

constexpr int kWinW = 560, kWinH = 420;
constexpr int kMaxEntries = 200;
constexpr int kRowH = 22;
constexpr int kListX = 6, kListY = 74, kListW = kWinW - 12 - 8;
constexpr int kRows = 13;

constexpr uint32_t kBg = 0xffffff, kBar = 0xd8dce4, kText = 0x000000,
                   kSelBg = 0x3366cc, kSelText = 0xffffff, kGray = 0x707070,
                   kBtn = 0xf2f4f8, kBtnEdge = 0x8890a0, kDim = 0xb0b4bc;

struct Entry { char name[16]; bool is_dir; unsigned size; unsigned short date, time; };
struct Button { int x, y, w, h; const char* label; int id; };
enum { kUp = 1, kHome, kNew, kRename, kTrash, kRestore, kEmpty, kDelete, kRoot, kCopy, kCut, kPaste };

uint64_t layer = 0;
char cur_path[128] = "/home";
Entry entries[kMaxEntries];
int count = 0, sel = -1, scroll = 0;
bool selected[kMaxEntries];        // 複数選択(選択されている行)
int anchor = -1;                   // Shift で範囲選択するときの起点
// ドラッグ&ドロップ(0=なし 1=ドラッグ候補 2=ドラッグ中)
int drag_state = 0, drag_x0 = 0, drag_y0 = 0, drag_x = 0, drag_y = 0;
int drop_row = -1, pending_collapse = -1;
char message[96] = "";
// 入力モード(0=なし 1=新しいフォルダ 2=名前変更)
int prompt_mode = 0;
char prompt_buf[16] = "";
unsigned long last_click_tick = 0;
int last_click_row = -1;

uint32_t icon_folder[256], icon_file[256], icon_app[256], icon_text[256], icon_code[256],
         icon_image[256], icon_trash[256];
bool have_icons = false;

const uint64_t kNoRedraw = 0x00000001ull << 32;

bool LoadXic(const char* path, uint32_t* out) {
  auto [fd, err] = SyscallOpenFile(path, 0);
  if (err) return false;
  unsigned char buf[6 + 16 * 16 * 4];
  auto [n, err2] = SyscallReadFile(fd, buf, sizeof(buf));
  if (err2 || n < sizeof(buf) || memcmp(buf, "XIC1", 4) != 0 || buf[4] != 16 || buf[5] != 16) {
    return false;
  }
  memcpy(out, buf + 6, 16 * 16 * 4);
  return true;
}

void LoadIcons() {
  have_icons = LoadXic("/icons/S_FOLDER.XIC", icon_folder) &
               LoadXic("/icons/S_FILE.XIC", icon_file) &
               LoadXic("/icons/S_APP.XIC", icon_app) &
               LoadXic("/icons/S_TEXT.XIC", icon_text) &
               LoadXic("/icons/S_CODE.XIC", icon_code) &
               LoadXic("/icons/S_IMAGE.XIC", icon_image) &
               LoadXic("/icons/S_TRASH.XIC", icon_trash);
}

bool EndsWith(const char* s, const char* ext) {
  const size_t n = strlen(s), m = strlen(ext);
  if (n < m) return false;
  for (size_t i = 0; i < m; ++i) {
    char a = s[n - m + i], b = ext[i];
    if (a >= 'a' && a <= 'z') a -= 32;
    if (b >= 'a' && b <= 'z') b -= 32;
    if (a != b) return false;
  }
  return true;
}

bool InTrash() { return strcmp(cur_path, "/trash") == 0; }

const uint32_t* IconFor(const Entry& e) {
  if (e.is_dir) return strcmp(e.name, "TRASH") == 0 && strcmp(cur_path, "/") == 0 ? icon_trash : icon_folder;
  if (EndsWith(e.name, ".XH") || EndsWith(e.name, ".XA") || EndsWith(e.name, ".C") ||
      EndsWith(e.name, ".CPP") || EndsWith(e.name, ".H")) return icon_code;
  if (EndsWith(e.name, ".TXT") || EndsWith(e.name, ".MD") || EndsWith(e.name, ".LNK")) return icon_text;
  if (EndsWith(e.name, ".JPG") || EndsWith(e.name, ".BMP")) return icon_image;
  if (strcmp(cur_path, "/apps") == 0 && !strchr(e.name, '.')) return icon_app;
  return icon_file;
}

void Join(const char* name, char* out, size_t n) {
  snprintf(out, n, "%s%s%s", cur_path, strcmp(cur_path, "/") == 0 ? "" : "/", name);
}

void Refresh() {
  count = 0;
  DirInfo info;
  for (int i = 0; i < kMaxEntries; ++i) {
    auto [ok, err] = SyscallReadDir(cur_path, i, &info);
    if (err) break;
    strncpy(entries[count].name, info.name, 15);
    entries[count].name[15] = '\0';
    entries[count].is_dir = info.is_dir;
    entries[count].size = info.size;
    entries[count].date = info.date;
    entries[count].time = info.time;
    ++count;
  }
  // フォルダ → ファイルの順、名前順(挿入ソート)
  for (int i = 1; i < count; ++i) {
    Entry t = entries[i];
    int j = i - 1;
    while (j >= 0 && ((entries[j].is_dir < t.is_dir) ||
                      (entries[j].is_dir == t.is_dir && strcmp(entries[j].name, t.name) > 0))) {
      entries[j + 1] = entries[j];
      --j;
    }
    entries[j + 1] = t;
  }
  if (sel >= count) sel = count - 1;
  if (count > 0 && sel < 0) sel = 0;
  memset(selected, 0, sizeof(selected));
  if (sel >= 0) { selected[sel] = true; anchor = sel; } else anchor = -1;
  if (scroll > sel) scroll = sel < 0 ? 0 : sel;
  if (sel >= scroll + kRows) scroll = sel - kRows + 1;
}

void Text(int x, int y, uint32_t color, const char* s) { SyscallWinWriteString(layer | kNoRedraw, x, y, color, s); }
void Fill(int x, int y, int w, int h, uint32_t c) { SyscallWinFillRectangle(layer | kNoRedraw, x, y, w, h, c); }

void DrawButton(const Button& b, bool enabled) {
  Fill(b.x, b.y, b.w, b.h, kBtnEdge);
  Fill(b.x + 1, b.y + 1, b.w - 2, b.h - 2, kBtn);
  const int tw = static_cast<int>(strlen(b.label)) * 8;
  Text(b.x + (b.w - tw) / 2, b.y + 4, enabled ? kText : kDim, b.label);
}

Button buttons[12];
int num_buttons = 0;

void Layout() {
  num_buttons = 0;
  int x = 6;
  auto add = [&](const char* label, int id, int w) {
    buttons[num_buttons++] = {x, 28, w, 22, label, id};
    x += w + 4;
  };
  add("Up", kUp, 36);
  add("Home", kHome, 52);
  add("/", kRoot, 28);
  if (InTrash()) {
    add("Restore", kRestore, 68);
    add("Delete", kDelete, 60);
    add("Empty", kEmpty, 56);
  } else {
    add("New", kNew, 44);
    add("Rename", kRename, 68);
    add("Trash", kTrash, 56);
    add("Copy", kCopy, 52);
    add("Cut", kCut, 44);
    add("Paste", kPaste, 52);
  }
}

int SelCount() {
  int n = 0;
  for (int i = 0; i < count; ++i) n += selected[i] ? 1 : 0;
  return n;
}

void Draw() {
  Layout();
  Fill(4, 24, kWinW - 8, kWinH - 28, kBg);
  Fill(4, 24, kWinW - 8, 56 - 4, kBar);
  for (int i = 0; i < num_buttons; ++i) DrawButton(buttons[i], true);
  // パス表示
  Fill(6, 54, kWinW - 12 - 8, 18, kBtnEdge);
  Fill(7, 55, kWinW - 14 - 8, 16, kBg);
  Text(10, 55, kText, cur_path);

  for (int r = 0; r < kRows; ++r) {
    const int idx = scroll + r;
    const int y = kListY + r * kRowH;
    if (idx >= count) break;
    const bool s = selected[idx];
    if (s) Fill(kListX, y, kListW, kRowH, kSelBg);
    if (have_icons) SyscallWinBlit(layer | kNoRedraw, kListX + 4, y + 3, 16, 16, IconFor(entries[idx]));
    Text(kListX + 28, y + 3, s ? kSelText : kText, entries[idx].name);
    {
      char when[24];
      if (entries[idx].date == 0) {
        snprintf(when, sizeof(when), "----");
      } else {
        const unsigned d = entries[idx].date, t = entries[idx].time;
        snprintf(when, sizeof(when), "%04u-%02u-%02u %02u:%02u", 1980 + (d >> 9), (d >> 5) & 15,
                 d & 31, t >> 11, (t >> 5) & 63);
      }
      Text(kListX + 168, y + 3, s ? kSelText : kGray, when);
    }
    if (!entries[idx].is_dir) {
      char sz[24];
      if (entries[idx].size >= 1024) snprintf(sz, sizeof(sz), "%u KB", (entries[idx].size + 1023) / 1024);
      else snprintf(sz, sizeof(sz), "%u B", entries[idx].size);
      Text(kListX + kListW - 8 * static_cast<int>(strlen(sz)) - 8, y + 3, s ? kSelText : kGray, sz);
    } else {
      Text(kListX + kListW - 8 * 5 - 8, y + 3, s ? kSelText : kGray, "<DIR>");
    }
  }
  if (count == 0) Text(kListX + 8, kListY + 6, kGray, InTrash() ? "(trash is empty)" : "(empty)");

  // ドラッグ中: 落とし先のフォルダ行を枠で示し、カーソル脇に件数を出す
  if (drag_state == 2) {
    if (drop_row >= scroll && drop_row < scroll + kRows) {
      const int y = kListY + (drop_row - scroll) * kRowH;
      Fill(kListX, y, kListW, 2, 0xffa000);
      Fill(kListX, y + kRowH - 2, kListW, 2, 0xffa000);
      Fill(kListX, y, 2, kRowH, 0xffa000);
      Fill(kListX + kListW - 2, y, 2, kRowH, 0xffa000);
    }
    if (drag_x >= 0 && drag_x < kWinW - 90 && drag_y >= 0 && drag_y < kWinH - 24) {
      char lab[24];
      snprintf(lab, sizeof(lab), "%d item%s", SelCount(), SelCount() == 1 ? "" : "s");
      const int lw = static_cast<int>(strlen(lab)) * 8 + 10;
      Fill(drag_x + 12, drag_y + 8, lw, 20, 0x303040);
      Text(drag_x + 17, drag_y + 10, 0xffffff, lab);
    }
  }

  // ステータス行 / 入力欄
  Fill(4, kWinH - 28, kWinW - 8, 24, kBar);
  char line[128];
  if (prompt_mode) {
    snprintf(line, sizeof(line), "%s: %s_", prompt_mode == 1 ? "New folder" : "Rename to", prompt_buf);
    Text(10, kWinH - 24, 0x0000a0, line);
  } else if (drag_state == 2) {
    Text(10, kWinH - 24, 0x0000a0, "Drop on a folder, a window, or the Trash icon");
  } else if (message[0]) {
    Text(10, kWinH - 24, 0xa00000, message);
  } else {
    const int sc = SelCount();
    if (sc > 1) snprintf(line, sizeof(line), "%d items, %d selected", count, sc);
    else snprintf(line, sizeof(line), "%d items", count);
    Text(10, kWinH - 24, kGray, line);
  }
  SyscallWinRedraw(layer);
}

void SetMessage(const char* m) { snprintf(message, sizeof(message), "%s", m); }

void Navigate(const char* path) {
  strncpy(cur_path, path, sizeof(cur_path) - 1);
  cur_path[sizeof(cur_path) - 1] = '\0';
  sel = -1; scroll = 0; message[0] = '\0';
  Refresh();
}

void GoUp() {
  char* slash = strrchr(cur_path, '/');
  if (!slash || slash == cur_path) { Navigate("/"); return; }
  *slash = '\0';
  Navigate(cur_path);
}

void Open(const Entry& e) {
  char p[160];
  if (e.is_dir) {
    Join(e.name, p, sizeof(p));
    Navigate(p);
    return;
  }
  char cmd[64];
  int flags = 0;
  if (EndsWith(e.name, ".XH")) { snprintf(cmd, sizeof(cmd), "xhl %s", e.name); flags = LAUNCH_WITH_TERMINAL; }
  else if (EndsWith(e.name, ".XA")) { snprintf(cmd, sizeof(cmd), "xasm %s", e.name); flags = LAUNCH_WITH_TERMINAL; }
  else if (EndsWith(e.name, ".JPG") || EndsWith(e.name, ".BMP")) snprintf(cmd, sizeof(cmd), "gview %s", e.name);
  else if (strcmp(cur_path, "/apps") == 0 && !strchr(e.name, '.')) snprintf(cmd, sizeof(cmd), "%s", e.name);
  else snprintf(cmd, sizeof(cmd), "edit %s", e.name);
  SyscallLaunch(cmd, flags, cur_path);
  snprintf(message, sizeof(message), "opened %s", e.name);
}

void Op(int op, const char* a, const char* b, const char* ok_msg) {
  auto [v, err] = SyscallFsOp(op, a, b);
  if (err) snprintf(message, sizeof(message), "failed: %s", strerror(err));
  else SetMessage(ok_msg);
  Refresh();
}

// ---- コピー / 切り取り / 貼り付け(クリップボードは他の Files ウィンドウとも共有) ----
bool NameExists(const char* name) {
  for (int i = 0; i < count; ++i) if (strcasecmp(entries[i].name, name) == 0) return true;
  return false;
}

// 同じ名前が既にあれば NAME~1.EXT のように空き名を作る
void UniqueName(const char* name, char* out, size_t n) {
  if (!NameExists(name)) { snprintf(out, n, "%s", name); return; }
  char base[16];
  const char* dot = strrchr(name, '.');
  const size_t bl = dot ? static_cast<size_t>(dot - name) : strlen(name);
  memcpy(base, name, bl);
  base[bl] = '\0';
  for (int k = 1; k < 100; ++k) {
    char suf[8];
    snprintf(suf, sizeof(suf), "~%d", k);
    size_t keep = 8 - strlen(suf);
    if (keep > bl) keep = bl;
    char cand[32];
    snprintf(cand, sizeof(cand), "%.*s%s%s", static_cast<int>(keep), base, suf, dot ? dot : "");
    if (!NameExists(cand)) { snprintf(out, n, "%s", cand); return; }
  }
  snprintf(out, n, "%s", name);
}

bool CopyFileData(const char* src, const char* dst) {
  FILE* in = fopen(src, "rb");
  if (!in) return false;
  FILE* out = fopen(dst, "wb");
  if (!out) { fclose(in); return false; }
  static char tmp[4096];
  size_t r;
  bool ok = true;
  while ((r = fread(tmp, 1, sizeof(tmp), in)) > 0) {
    if (fwrite(tmp, 1, r, out) != r) { ok = false; break; }
  }
  fclose(in);
  fclose(out);
  return ok;
}

int copied_items = 0;

bool CopyTree(const char* src, const char* dst, bool is_dir, int depth) {
  if (!is_dir) {
    const bool ok = CopyFileData(src, dst);
    if (ok) ++copied_items;
    return ok;
  }
  if (depth > 8) return false;
  auto [v, err] = SyscallFsOp(FSOP_MKDIR, dst, nullptr);
  if (err) return false;
  DirInfo info;
  for (int i = 0; i < kMaxEntries; ++i) {
    auto [ok, e2] = SyscallReadDir(src, i, &info);
    if (e2) break;
    char s2[200], d2[200];
    snprintf(s2, sizeof(s2), "%s/%s", src, info.name);
    snprintf(d2, sizeof(d2), "%s/%s", dst, info.name);
    if (!CopyTree(s2, d2, info.is_dir, depth + 1)) return false;
  }
  return true;
}

// ---- 選択 ----
void SelectOnly(int i) {
  memset(selected, 0, sizeof(selected));
  sel = i;
  anchor = i;
  if (i >= 0 && i < count) selected[i] = true;
}

void SelectRange(int a, int b) {
  if (a < 0) a = b;
  const int lo = a < b ? a : b, hi = a < b ? b : a;
  memset(selected, 0, sizeof(selected));
  for (int i = lo; i <= hi && i < count; ++i) selected[i] = true;
  sel = b;
}

void EnsureVisible() {
  if (sel < scroll) scroll = sel;
  if (sel >= scroll + kRows) scroll = sel - kRows + 1;
  if (scroll < 0) scroll = 0;
}

int RowAt(int x, int y) {
  if (x < kListX || x >= kListX + kListW || y < kListY || y >= kListY + kRows * kRowH) return -1;
  const int idx = scroll + (y - kListY) / kRowH;
  return idx < count ? idx : -1;
}

// 選択中の項目を "F"/"D" + 絶対パス の行にして payload へ(header があれば先頭行に)
void BuildPayload(char* out, size_t cap, const char* header) {
  size_t n = 0;
  out[0] = '\0';
  if (header) n += snprintf(out + n, cap - n, "%s\n", header);
  for (int i = 0; i < count; ++i) {
    if (!selected[i]) continue;
    char p[160];
    Join(entries[i].name, p, sizeof(p));
    if (n + strlen(p) + 4 >= cap) break;
    n += snprintf(out + n, cap - n, "%c%s\n", entries[i].is_dir ? 'D' : 'F', p);
  }
}

// 選択中の全項目に FsOp を適用する(名前を先に控えてから実行)
void ApplyToSelected(int op, const char* what) {
  static char names[kMaxEntries][16];
  int n = 0;
  for (int i = 0; i < count; ++i) {
    if (selected[i]) { strncpy(names[n], entries[i].name, 15); names[n][15] = '\0'; ++n; }
  }
  int ok = 0, fail = 0, last = 0;
  for (int k = 0; k < n; ++k) {
    char p[160];
    Join(names[k], p, sizeof(p));
    auto [v, err] = SyscallFsOp(op, op == FSOP_RESTORE ? names[k] : p, nullptr);
    if (err) { ++fail; last = err; } else { ++ok; }
  }
  Refresh();
  if (fail) snprintf(message, sizeof(message), "%d %s, %d failed: %s", ok, what, fail, strerror(last));
  else snprintf(message, sizeof(message), "%d item%s %s", ok, ok == 1 ? "" : "s", what);
}

void ClipPut(bool cut) {
  static char payload[4096];
  BuildPayload(payload, sizeof(payload), cut ? "X" : "C");
  SyscallClipSet(CLIP_FILES, payload, strlen(payload));
  snprintf(message, sizeof(message), "%s: %d item%s", cut ? "cut" : "copied", SelCount(),
           SelCount() == 1 ? "" : "s");
}

// 1項目を貼り付ける(cut なら移動)。成功で true。名前の衝突確認のため毎回 Refresh する。
bool PasteOne(bool is_dir, const char* src, bool cut) {
  const char* slash = strrchr(src, '/');
  const char* base = slash ? slash + 1 : src;
  char parent[160];
  snprintf(parent, sizeof(parent), "%.*s", slash == src ? 1 : static_cast<int>(slash - src), src);
  if (cut && strcmp(parent, cur_path) == 0) return false;
  char name[24], dst[200];
  UniqueName(base, name, sizeof(name));
  Join(name, dst, sizeof(dst));
  const size_t sl = strlen(src);
  if (is_dir && strncmp(dst, src, sl) == 0 && (dst[sl] == '/' || dst[sl] == '\0')) return false;
  bool ok;
  if (cut) {
    auto [v, err] = SyscallFsOp(FSOP_MOVE, src, dst);
    ok = !err;
  } else {
    ok = CopyTree(src, dst, is_dir, 0);
  }
  Refresh();
  return ok;
}

void DoPaste() {
  static char payload[4096];
  int kind = -1;
  auto [n, err] = SyscallClipGet(&kind, payload, sizeof(payload) - 1);
  if (err || kind != CLIP_FILES || n < 4) { SetMessage("nothing to paste"); return; }
  payload[n] = '\0';
  char* nl = strchr(payload, '\n');
  if (!nl) return;
  *nl = '\0';
  const bool cut = payload[0] == 'X';
  int done = 0, failed = 0;
  copied_items = 0;
  for (char* line = nl + 1; *line;) {
    char* e = strchr(line, '\n');
    if (e) *e = '\0';
    if (line[0] && line[1]) { if (PasteOne(line[0] == 'D', line + 1, cut)) ++done; else ++failed; }
    if (!e) break;
    line = e + 1;
  }
  if (cut) SyscallClipSet(CLIP_FILES, "", 0);
  if (failed) snprintf(message, sizeof(message), "pasted %d, skipped %d", done, failed);
  else snprintf(message, sizeof(message), "pasted %d item%s", done, done == 1 ? "" : "s");
}

// 選択中の項目をフォルダ dir へ移す(ドラッグ&ドロップ)
void MoveSelectedInto(const char* dir_path) {
  static char names[kMaxEntries][16];
  int n = 0;
  for (int i = 0; i < count; ++i) {
    if (selected[i]) { strncpy(names[n], entries[i].name, 15); names[n][15] = '\0'; ++n; }
  }
  int ok = 0, fail = 0;
  for (int k = 0; k < n; ++k) {
    char p[160];
    Join(names[k], p, sizeof(p));
    auto [v, err] = SyscallFsOp(FSOP_MOVE, p, dir_path);
    if (err) ++fail; else ++ok;
  }
  Refresh();
  if (fail) snprintf(message, sizeof(message), "moved %d, failed %d", ok, fail);
  else snprintf(message, sizeof(message), "moved %d item%s", ok, ok == 1 ? "" : "s");
}

// 他のウィンドウから落とされた項目を受け取る(行にフォルダがあればその中へ、なければこのフォルダへ移動)
void OnDropReceived(int x, int y) {
  static char payload[4096];
  auto [n, err] = SyscallDragGet(payload, sizeof(payload));
  if (err || n == 0) return;
  char target[160];
  const int r = RowAt(x, y);
  if (r >= 0 && entries[r].is_dir) Join(entries[r].name, target, sizeof(target));
  else snprintf(target, sizeof(target), "%s", cur_path);
  int ok = 0, skipped = 0;
  for (char* line = payload; *line;) {
    char* e = strchr(line, '\n');
    if (e) *e = '\0';
    if (line[0] && line[1]) {
      const char* src = line + 1;
      const char* slash = strrchr(src, '/');
      char parent[160];
      snprintf(parent, sizeof(parent), "%.*s", slash == src ? 1 : static_cast<int>(slash - src), src);
      const size_t sl = strlen(src);
      const bool inside_self = strncmp(target, src, sl) == 0 && (target[sl] == '/' || target[sl] == '\0');
      if (strcmp(parent, target) == 0 || inside_self) {
        ++skipped;
      } else {
        auto [v, e2] = SyscallFsOp(FSOP_MOVE, src, target);
        if (e2) ++skipped; else ++ok;
      }
    }
    if (!e) break;
    line = e + 1;
  }
  Refresh();
  if (skipped) snprintf(message, sizeof(message), "received %d, skipped %d", ok, skipped);
  else snprintf(message, sizeof(message), "received %d item%s", ok, ok == 1 ? "" : "s");
}

void DoButton(int id) {
  message[0] = '\0';
  const int sc = SelCount();
  switch (id) {
    case kUp: GoUp(); break;
    case kHome: Navigate("/home"); break;
    case kRoot: Navigate("/"); break;
    case kNew: prompt_mode = 1; prompt_buf[0] = '\0'; break;
    case kRename:
      if (sc == 1 && sel >= 0) { prompt_mode = 2; snprintf(prompt_buf, sizeof(prompt_buf), "%s", entries[sel].name); }
      else SetMessage(sc == 0 ? "select an item first" : "select one item to rename");
      break;
    case kTrash:
      if (sc > 0) ApplyToSelected(FSOP_TRASH, "moved to trash"); else SetMessage("select an item first");
      break;
    case kRestore:
      if (sc > 0) ApplyToSelected(FSOP_RESTORE, "restored"); else SetMessage("select an item first");
      break;
    case kDelete:
      if (sc > 0) ApplyToSelected(FSOP_REMOVE_ALL, "deleted permanently"); else SetMessage("select an item first");
      break;
    case kEmpty: Op(FSOP_EMPTY_TRASH, nullptr, nullptr, "trash emptied"); break;
    case kCopy: case kCut:
      if (sc > 0) ClipPut(id == kCut); else SetMessage("select an item first");
      break;
    case kPaste: DoPaste(); break;
  }
}

void ConfirmPrompt() {
  const int mode = prompt_mode;
  prompt_mode = 0;
  if (prompt_buf[0] == '\0') return;
  char a[160], b[160];
  if (mode == 1) {
    Join(prompt_buf, a, sizeof(a));
    Op(FSOP_MKDIR, a, nullptr, "folder created");
  } else if (sel >= 0 && sel < count) {
    Join(entries[sel].name, a, sizeof(a));
    Join(prompt_buf, b, sizeof(b));
    Op(FSOP_MOVE, a, b, "renamed");
  }
}

void MoveSel(int d, bool extend) {
  if (count == 0) return;
  sel += d;
  if (sel < 0) sel = 0;
  if (sel >= count) sel = count - 1;
  if (extend) SelectRange(anchor, sel); else SelectOnly(sel);
  EnsureVisible();
}

void OnKey(unsigned char modifier, unsigned char keycode, char ascii, int press) {
  if (!press) return;
  if (prompt_mode) {
    if (ascii == '\n' || ascii == '\r') ConfirmPrompt();
    else if (ascii == 0x1b) prompt_mode = 0;
    else if (ascii == 0x08 || ascii == 0x7f) {
      const size_t n = strlen(prompt_buf);
      if (n) prompt_buf[n - 1] = '\0';
    } else if (ascii >= 0x20 && ascii < 0x7f) {
      const size_t n = strlen(prompt_buf);
      if (n < 12) { prompt_buf[n] = ascii; prompt_buf[n + 1] = '\0'; }
    }
    return;
  }
  message[0] = '\0';
  const bool ctrl = (modifier & 0x11) != 0, shift = (modifier & 0x22) != 0;
  if (ctrl) {
    const char lower = (ascii >= 'A' && ascii <= 'Z') ? ascii + 32 : ascii;
    if (lower == 'a') {                                  // 全選択
      for (int i = 0; i < count; ++i) selected[i] = true;
      return;
    }
    if (!InTrash()) {
      if (lower == 'c') { DoButton(kCopy); return; }
      if (lower == 'x') { DoButton(kCut); return; }
      if (lower == 'v') { DoButton(kPaste); return; }
    }
  }
  switch (keycode) {
    case 0x52: MoveSel(-1, shift); return;               // ↑
    case 0x51: MoveSel(1, shift); return;                // ↓
    case 0x4b: MoveSel(-kRows, shift); return;           // PageUp
    case 0x4e: MoveSel(kRows, shift); return;            // PageDown
    case 0x4a: if (count) { sel = 0; if (shift) SelectRange(anchor, 0); else SelectOnly(0); scroll = 0; } return;   // Home
    case 0x4d: if (count) { sel = count - 1; if (shift) SelectRange(anchor, sel); else SelectOnly(sel); EnsureVisible(); } return;  // End
    case 0x4c: DoButton(InTrash() ? kDelete : kTrash); return;  // Delete
    case 0x3b: DoButton(kRename); return;                // F2
    case 0x3e: Refresh(); return;                        // F5
  }
  if (ascii == '\n' || ascii == '\r') { if (sel >= 0 && sel < count) Open(entries[sel]); }
  else if (ascii == 0x08) GoUp();
  else if ((ascii == 'n' || ascii == 'N') && !InTrash()) DoButton(kNew);
  else if ((ascii == 'r' || ascii == 'R') && !InTrash()) DoButton(kRename);
}

// ---- マウス: クリック(Ctrl/Shift で複数選択)とドラッグ&ドロップ ----
void OnPress(int x, int y) {
  message[0] = '\0';
  for (int i = 0; i < num_buttons; ++i) {
    const auto& b = buttons[i];
    if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) { DoButton(b.id); return; }
  }
  const int idx = RowAt(x, y);
  if (idx < 0) return;
  auto [mods, merr] = SyscallGetModifiers();
  const bool ctrl = (mods & 0x11) != 0, shift = (mods & 0x22) != 0;
  pending_collapse = -1;
  if (ctrl) {                       // Ctrl+クリック: 1つずつ選択を切り替える
    selected[idx] = !selected[idx];
    sel = idx;
    anchor = idx;
    last_click_row = -1;
    return;
  }
  if (shift) {                      // Shift+クリック: 起点から範囲選択
    SelectRange(anchor, idx);
    last_click_row = -1;
    return;
  }
  auto [tick, freq] = SyscallGetCurrentTick();
  const bool dbl = idx == last_click_row && (tick - last_click_tick) * 1000 / freq < 600;
  if (selected[idx] && SelCount() > 1) {
    pending_collapse = idx;         // 複数選択の中の1つ: ドラッグしなければ離したときに1つだけ選択
    sel = idx;
  } else {
    SelectOnly(idx);
  }
  last_click_row = idx;
  last_click_tick = tick;
  if (dbl) { Open(entries[idx]); last_click_row = -1; return; }
  drag_state = 1;                   // ドラッグ候補
  drag_x0 = drag_x = x;
  drag_y0 = drag_y = y;
}

void FinishDrag(int x, int y) {
  const bool inside = x >= 0 && x < kWinW && y >= 0 && y < kWinH;
  drag_state = 0;
  if (inside) {
    const int r = RowAt(x, y);
    if (r >= 0 && entries[r].is_dir && !selected[r]) {
      char dir[160];
      Join(entries[r].name, dir, sizeof(dir));
      MoveSelectedInto(dir);
    }
    return;
  }
  // ウィンドウの外: デスクトップのゴミ箱、または別のウィンドウへ落とす
  static char payload[4096];
  BuildPayload(payload, sizeof(payload), nullptr);
  auto [res, err] = SyscallDragDrop(payload);
  if (res == 1) {
    SetMessage("moved to trash");
    Refresh();
  } else if (res == 2) {
    SetMessage("dropped");
    SyscallCreateTimer(TIMER_ONESHOT_REL, 1, 600);   // 相手の処理が終わった頃に一覧を更新
  } else {
    SetMessage("nothing there to drop on");
  }
}

bool OnRelease(int x, int y) {
  const int st = drag_state;
  if (st == 2) {
    FinishDrag(x, y);
  } else if (pending_collapse >= 0) {
    SelectOnly(pending_collapse);
  }
  drag_state = 0;
  pending_collapse = -1;
  drop_row = -1;
  return true;
}

bool OnMove(int x, int y, int buttons) {
  if (!(buttons & 1) || drag_state == 0) return false;
  if (drag_state == 1) {
    const int dx = x - drag_x0, dy = y - drag_y0;
    if (dx * dx + dy * dy < 36) return false;
    drag_state = 2;
    pending_collapse = -1;
  }
  drag_x = x;
  drag_y = y;
  const int r = RowAt(x, y);
  drop_row = (r >= 0 && entries[r].is_dir && !selected[r]) ? r : -1;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 2) { strncpy(cur_path, argv[1], sizeof(cur_path) - 1); }
  auto [layer_id, err] = SyscallOpenWindow(kWinW, kWinH, 70, 50, "Files");
  if (err) return err;
  layer = layer_id;
  LoadIcons();
  Refresh();
  Draw();

  AppEvent ev[1];
  while (true) {
    auto [n, e] = SyscallReadEvent(ev, 1);
    if (e) break;
    if (ev[0].type == AppEvent::kQuit) break;
    bool redraw = true;
    switch (ev[0].type) {
      case AppEvent::kMouseButton: {
        const auto& m = ev[0].arg.mouse_button;
        if (m.button == 0) {
          if (m.press) OnPress(m.x, m.y); else OnRelease(m.x, m.y);
        }
        break;
      }
      case AppEvent::kMouseMove:
        redraw = OnMove(ev[0].arg.mouse_move.x, ev[0].arg.mouse_move.y, ev[0].arg.mouse_move.buttons);
        break;
      case AppEvent::kKeyPush:
        OnKey(ev[0].arg.keypush.modifier, ev[0].arg.keypush.keycode, ev[0].arg.keypush.ascii,
              ev[0].arg.keypush.press);
        break;
      case AppEvent::kDrop:
        OnDropReceived(ev[0].arg.drop.x, ev[0].arg.drop.y);
        break;
      case AppEvent::kTimerTimeout:
        Refresh();
        break;
      default:
        redraw = false;
    }
    if (redraw) Draw();
  }
  SyscallCloseWindow(layer);
  return 0;
}

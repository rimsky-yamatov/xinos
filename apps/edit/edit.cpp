// edit: XinOS テキストエディタ。 使い方: edit [ファイル]
//
// 操作:  Ctrl+S 保存 / Ctrl+O 開く / Ctrl+N 新規 / Ctrl+Q 終了
//        Ctrl+F 検索(F3 または Ctrl+G で次へ) / Ctrl+Z 元に戻す / Ctrl+Y やり直す
//        矢印・Home/End・PageUp/PageDown でカーソル移動 / クリックでカーソル移動
// UTF-8 の日本語を表示できます(入力は ASCII のみ)。.xh(xhl)は色分け表示します。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cerrno>
#include <cctype>
#include "../syscall.h"

namespace {

constexpr int kWinW = 640, kWinH = 420;
constexpr int kGutter = 46, kTextX = kGutter + 4, kTextY = 26, kRowH = 16;
constexpr int kRows = 23;
constexpr int kTextW = kWinW - kTextX - 8;
constexpr int kStatusY = kWinH - 22;
constexpr size_t kMax = 60000;
constexpr int kMaxOps = 4096;
constexpr int kMaxCol = 512;

constexpr uint32_t kBg = 0xffffff, kGutterBg = 0xe8eaf0, kGutterFg = 0x808898,
                   kCurLine = 0xfff8dc, kText = 0x000000, kStatusBg = 0xd8dce4,
                   kComment = 0x008000, kKeyword = 0x0000c0, kString = 0xb05000,
                   kNumber = 0x8000a0, kMsg = 0xa00000, kPromptFg = 0x0000a0;

const uint64_t kNoRedraw = 0x00000001ull << 32;

// ---- 状態 ----
char buf[kMax + 1];
size_t len = 0, cur = 0;
char path[128] = "";
bool has_path = false, modified = false;
int top_line = 0, hscroll = 0, want_x = -1;
char message[96] = "";
uint64_t layer = 0;
bool quit_requested = false;

// 入力欄: 0=なし 1=名前を付けて保存 2=開く 3=検索 4=終了確認 5=新規/開く前の破棄確認
int mode = 0;
char pbuf[128] = "";
char last_find[64] = "";
int pending = 0;  // mode 5 の後に行う操作(2=開く 1=新規)

struct Op { bool ins; size_t off; unsigned char n; char d[4]; };
Op ops[kMaxOps];
int nops = 0, opcur = 0;

enum Lang { kPlain, kXhl, kXasm } lang = kPlain;

// ---- UTF-8 ----
int Utf8Len(unsigned char c) {
  if (c < 0x80) return 1;
  if ((c & 0xe0) == 0xc0) return 2;
  if ((c & 0xf0) == 0xe0) return 3;
  if ((c & 0xf8) == 0xf0) return 4;
  return 1;
}
int CharLenAt(size_t off) {
  int n = Utf8Len(static_cast<unsigned char>(buf[off]));
  if (off + n > len) n = static_cast<int>(len - off);
  return n < 1 ? 1 : n;
}
int WidthAt(size_t off) { return static_cast<unsigned char>(buf[off]) < 0x80 ? 8 : 16; }
size_t PrevChar(size_t off) {
  if (off == 0) return 0;
  --off;
  while (off > 0 && (static_cast<unsigned char>(buf[off]) & 0xc0) == 0x80) --off;
  return off;
}

// ---- 行 ----
size_t LineStart(size_t off) {
  while (off > 0 && buf[off - 1] != '\n') --off;
  return off;
}
size_t LineEnd(size_t off) {
  while (off < len && buf[off] != '\n') ++off;
  return off;
}
int LineNo(size_t off) {
  int n = 0;
  for (size_t i = 0; i < off && i < len; ++i) if (buf[i] == '\n') ++n;
  return n;
}
size_t OffsetOfLine(int line) {
  size_t off = 0;
  for (int l = 0; l < line; ++l) {
    off = LineEnd(off);
    if (off >= len) return len;
    ++off;
  }
  return off;
}
int TotalLines() { return LineNo(len) + 1; }
int XOf(size_t line_start, size_t off) {  // 行頭から off までの幅(px)
  int x = 0;
  for (size_t i = line_start; i < off && i < len;) {
    x += WidthAt(i);
    i += CharLenAt(i);
  }
  return x;
}
size_t OffsetAtX(size_t line_start, int x) {  // x(px)に最も近い文字境界
  size_t end = LineEnd(line_start), i = line_start;
  int cx = 0;
  while (i < end) {
    const int w = WidthAt(i);
    if (cx + w / 2 >= x) break;
    cx += w;
    i += CharLenAt(i);
  }
  return i;
}
int ColOf(size_t line_start, size_t off) {
  int c = 0;
  for (size_t i = line_start; i < off && i < len; i += CharLenAt(i)) ++c;
  return c;
}

void SetMsg(const char* fmt, const char* a = "", long b = 0) {
  snprintf(message, sizeof(message), fmt, a, b);
}

// ---- 編集(undo 付き) ----
void PushOp(bool ins, size_t off, const char* d, int n) {
  if (opcur < nops) nops = opcur;
  if (nops == kMaxOps) {
    memmove(ops, ops + 1, sizeof(Op) * (kMaxOps - 1));
    --nops;
  }
  Op& o = ops[nops++];
  o.ins = ins; o.off = off; o.n = n;
  memcpy(o.d, d, n);
  opcur = nops;
}
bool RawInsert(size_t off, const char* s, int n) {
  if (len + n > kMax) return false;
  memmove(buf + off + n, buf + off, len - off);
  memcpy(buf + off, s, n);
  len += n;
  modified = true;
  return true;
}
void RawDelete(size_t off, int n) {
  memmove(buf + off, buf + off + n, len - off - n);
  len -= n;
  modified = true;
}
void Insert(const char* s, int n) {
  if (!RawInsert(cur, s, n)) { SetMsg("buffer full"); return; }
  PushOp(true, cur, s, n);
  cur += n;
}
void DeleteAt(size_t off) {
  if (off >= len) return;
  const int n = CharLenAt(off);
  PushOp(false, off, buf + off, n);
  RawDelete(off, n);
}
void Undo() {
  if (opcur == 0) { SetMsg("nothing to undo"); return; }
  const Op o = ops[--opcur];
  if (o.ins) { RawDelete(o.off, o.n); cur = o.off; }
  else { RawInsert(o.off, o.d, o.n); cur = o.off + o.n; }
}
void Redo() {
  if (opcur >= nops) { SetMsg("nothing to redo"); return; }
  const Op o = ops[opcur++];
  if (o.ins) { RawInsert(o.off, o.d, o.n); cur = o.off + o.n; }
  else { RawDelete(o.off, o.n); cur = o.off; }
}

// ---- ファイル ----
void DetectLang() {
  lang = kPlain;
  const char* dot = strrchr(path, '.');
  if (!dot) return;
  if (strcasecmp(dot, ".xh") == 0) lang = kXhl;
  else if (strcasecmp(dot, ".xa") == 0) lang = kXasm;
}

bool LoadFile(const char* p) {
  FILE* fp = fopen(p, "rb");
  if (!fp) return false;
  size_t n = 0, r;
  static char tmp[4096];
  len = 0;
  while ((r = fread(tmp, 1, sizeof(tmp), fp)) > 0) {
    for (size_t i = 0; i < r; ++i) {
      if (tmp[i] == '\r') continue;                       // CRLF → LF
      if (tmp[i] == '\t') {                               // タブは空白4つに
        for (int k = 0; k < 4 && len < kMax; ++k) buf[len++] = ' ';
      } else if (len < kMax) {
        buf[len++] = tmp[i];
      }
    }
    n += r;
  }
  fclose(fp);
  snprintf(path, sizeof(path), "%s", p);
  has_path = true;
  modified = false;
  cur = 0; top_line = 0; hscroll = 0; nops = opcur = 0;
  DetectLang();
  if (n > kMax) SetMsg("file too large, truncated");
  return true;
}

void NewFile() {
  len = 0; cur = 0; top_line = 0; hscroll = 0; nops = opcur = 0;
  path[0] = '\0'; has_path = false; modified = false; lang = kPlain;
}

bool SaveTo(const char* p) {
  SyscallFsOp(FSOP_REMOVE, p, nullptr);   // 以前の内容を残さないため一度消す
  FILE* fp = fopen(p, "wb");
  if (!fp) return false;
  const bool ok = len == 0 || fwrite(buf, 1, len, fp) == len;
  fclose(fp);
  if (ok) {
    snprintf(path, sizeof(path), "%s", p);
    has_path = true;
    modified = false;
    DetectLang();
  }
  return ok;
}

void DoSave() {
  if (!has_path) { mode = 1; pbuf[0] = '\0'; return; }
  if (SaveTo(path)) SetMsg("saved (%ld bytes)", "", static_cast<long>(len));
  else SetMsg("save failed: %s", strerror(errno));
}

// ---- 検索 ----
void FindNext() {
  if (!last_find[0]) { SetMsg("no search text (Ctrl+F)"); return; }
  const size_t n = strlen(last_find);
  for (int pass = 0; pass < 2; ++pass) {
    size_t from = pass == 0 ? cur + (cur < len ? CharLenAt(cur) : 0) : 0;
    for (size_t i = from; i + n <= len; ++i) {
      if (memcmp(buf + i, last_find, n) == 0) {
        cur = i;
        if (pass == 1) SetMsg("wrapped to top");
        return;
      }
    }
  }
  SetMsg("not found: %s", last_find);
}

// ---- 色分け ----
bool IsKeyword(const char* s, int n) {
  static const char* kw[] = {"var", "if", "else", "while", "func", "return", "printf", "scanf", "halt", nullptr};
  for (int i = 0; kw[i]; ++i) if ((int)strlen(kw[i]) == n && strncmp(s, kw[i], n) == 0) return true;
  return false;
}
void Colorize(const char* s, int n, uint32_t* col) {
  for (int i = 0; i < n; ++i) col[i] = kText;
  if (lang == kPlain) return;
  for (int i = 0; i < n;) {
    const char c = s[i];
    if ((lang == kXhl && c == '/' && i + 1 < n && s[i + 1] == '/') || (lang == kXasm && c == ';')) {
      for (; i < n; ++i) col[i] = kComment;
    } else if (c == '"') {
      int j = i + 1;
      while (j < n && s[j] != '"') ++j;
      for (int k = i; k <= j && k < n; ++k) col[k] = kString;
      i = j + 1;
    } else if (isdigit(static_cast<unsigned char>(c))) {
      for (; i < n && isalnum(static_cast<unsigned char>(s[i])); ++i) col[i] = kNumber;
    } else if (isalpha(static_cast<unsigned char>(c)) || c == '_') {
      int j = i;
      while (j < n && (isalnum(static_cast<unsigned char>(s[j])) || s[j] == '_')) ++j;
      if (lang == kXhl && IsKeyword(s + i, j - i)) for (int k = i; k < j; ++k) col[k] = kKeyword;
      i = j;
    } else {
      ++i;
    }
  }
}

// ---- 描画 ----
void Fill(int x, int y, int w, int h, uint32_t c) { SyscallWinFillRectangle(layer | kNoRedraw, x, y, w, h, c); }
void Text(int x, int y, uint32_t c, const char* s) { SyscallWinWriteString(layer | kNoRedraw, x, y, c, s); }

void EnsureCursorVisible() {
  const int cl = LineNo(cur);
  if (cl < top_line) top_line = cl;
  if (cl >= top_line + kRows) top_line = cl - kRows + 1;
  const int x = XOf(LineStart(cur), cur);
  if (x < hscroll) hscroll = (x / 8) * 8;
  if (x + 16 > hscroll + kTextW) hscroll = ((x + 16 - kTextW) / 8 + 1) * 8;
  if (hscroll < 0) hscroll = 0;
}

void DrawLine(size_t ls, size_t le, int y) {
  static uint32_t col[kMaxCol];
  int n = static_cast<int>(le - ls);
  const int cn = n < kMaxCol ? n : kMaxCol;
  Colorize(buf + ls, cn, col);
  char run[256];
  int run_len = 0, run_x = 0;
  uint32_t run_col = kText;
  int x = 0;
  auto flush = [&]() {
    if (run_len > 0) {
      run[run_len] = '\0';
      Text(kTextX + run_x - hscroll, y, run_col, run);
      run_len = 0;
    }
  };
  for (size_t i = ls; i < le;) {
    const int cl = CharLenAt(i), w = WidthAt(i);
    const int idx = static_cast<int>(i - ls);
    const uint32_t c = idx < kMaxCol ? col[idx] : kText;
    if (x - hscroll >= kTextW) break;
    if (x - hscroll >= 0 && x - hscroll + w <= kTextW) {
      if (run_len == 0) { run_x = x; run_col = c; }
      if (c != run_col || run_len + cl >= static_cast<int>(sizeof(run)) - 1) {
        flush(); run_x = x; run_col = c;
      }
      for (int k = 0; k < cl; ++k) {
        const unsigned char b = buf[i + k];
        run[run_len++] = (b < 0x20) ? '?' : static_cast<char>(b);
      }
    } else {
      flush();
    }
    x += w;
    i += cl;
  }
  flush();
}

void Draw() {
  EnsureCursorVisible();
  const int cur_line = LineNo(cur);
  Fill(4, 24, kWinW - 8, kWinH - 28, kBg);
  Fill(4, 24, kGutter, kStatusY - 24, kGutterBg);

  size_t off = OffsetOfLine(top_line);
  int line = top_line;
  for (int row = 0; row < kRows; ++row) {
    const int y = kTextY + row * kRowH;
    const size_t le = LineEnd(off);
    if (line == cur_line) Fill(kGutter + 1, y, kWinW - kGutter - 5, kRowH, kCurLine);
    char num[12];
    snprintf(num, sizeof(num), "%4d", line + 1);
    Text(6, y, line == cur_line ? kText : kGutterFg, num);
    DrawLine(off, le, y);
    if (le >= len) break;
    off = le + 1;
    ++line;
  }

  // カーソル(縦棒)
  {
    const size_t ls = LineStart(cur);
    const int cx = kTextX + XOf(ls, cur) - hscroll;
    const int cy = kTextY + (cur_line - top_line) * kRowH;
    if (cy >= kTextY && cy < kTextY + kRows * kRowH) Fill(cx, cy, 2, kRowH, 0x000000);
  }

  // ステータス行 / 入力欄
  Fill(4, kStatusY, kWinW - 8, 20, kStatusBg);
  char st[160];
  if (mode == 1 || mode == 2 || mode == 3) {
    snprintf(st, sizeof(st), "%s: %s_", mode == 1 ? "Save as" : mode == 2 ? "Open" : "Find", pbuf);
    Text(8, kStatusY + 2, kPromptFg, st);
  } else if (mode == 4) {
    Text(8, kStatusY + 2, kPromptFg, "Save changes?  [y] save   [n] discard   [Esc] cancel");
  } else if (mode == 5) {
    Text(8, kStatusY + 2, kPromptFg, "Discard unsaved changes?  [y] yes   [n] no (cancel)");
  } else {
    const size_t ls = LineStart(cur);
    const char* name = has_path ? path : "(new file)";
    snprintf(st, sizeof(st), "%s%s | Ln %d Col %d | %lu B", name, modified ? " *" : "",
             cur_line + 1, ColOf(ls, cur) + 1, static_cast<unsigned long>(len));
    Text(8, kStatusY + 2, 0x303040, st);
    if (message[0]) {
      const int mw = static_cast<int>(strlen(message)) * 8;
      Text(kWinW - mw - 12, kStatusY + 2, kMsg, message);
    }
  }
  SyscallWinRedraw(layer);
}

// ---- 入力 ----
void MoveVertical(int dl) {
  const size_t ls = LineStart(cur);
  if (want_x < 0) want_x = XOf(ls, cur);
  if (dl < 0) {
    if (ls == 0) { cur = 0; return; }
    for (int i = 0; i < -dl && ls > 0; ++i) {
      const size_t prev_end = LineStart(cur) - 1;
      cur = LineStart(prev_end);
    }
  } else {
    for (int i = 0; i < dl; ++i) {
      const size_t e = LineEnd(cur);
      if (e >= len) { cur = len; break; }
      cur = e + 1;
    }
  }
  cur = OffsetAtX(LineStart(cur), want_x);
}

void FinishPrompt() {
  const int m = mode;
  mode = 0;
  if (m == 1) {
    if (pbuf[0] == '\0') return;
    if (SaveTo(pbuf)) SetMsg("saved (%ld bytes)", "", static_cast<long>(len));
    else SetMsg("save failed: %s", strerror(errno));
    if (quit_requested && !modified) quit_requested = false, mode = 0, pending = 99;
  } else if (m == 2) {
    if (pbuf[0] == '\0') return;
    if (!LoadFile(pbuf)) {
      // 存在しないパスは新規ファイルとして扱う
      NewFile();
      snprintf(path, sizeof(path), "%s", pbuf);
      has_path = true;
      DetectLang();
      SetMsg("new file: %s", path);
    }
  } else if (m == 3) {
    if (pbuf[0] == '\0') return;
    snprintf(last_find, sizeof(last_find), "%s", pbuf);
    FindNext();
  }
}

bool OnKey(uint8_t modifier, uint8_t keycode, char ascii, int press) {
  // 戻り値 true で終了
  if (!press) return false;
  const bool ctrl = (modifier & 0x11) != 0;
  message[0] = '\0';

  if (mode == 4) {  // 保存して終了?
    if (ascii == 'y' || ascii == 'Y') {
      mode = 0;
      if (!has_path) { mode = 1; pbuf[0] = '\0'; quit_requested = true; return false; }
      if (SaveTo(path)) return true;
      SetMsg("save failed: %s", strerror(errno));
    } else if (ascii == 'n' || ascii == 'N') {
      return true;
    } else if (keycode == 0x29 || ascii == 0x1b) {
      mode = 0;
    }
    return false;
  }
  if (mode == 5) {  // 破棄して開く/新規?
    if (ascii == 'y' || ascii == 'Y') {
      mode = 0;
      if (pending == 1) NewFile(); else { mode = 2; pbuf[0] = '\0'; }
    } else if (ascii == 'n' || ascii == 'N' || keycode == 0x29 || ascii == 0x1b) {
      mode = 0;
    }
    return false;
  }
  if (mode >= 1 && mode <= 3) {
    if (ascii == '\n' || ascii == '\r') FinishPrompt();
    else if (keycode == 0x29 || ascii == 0x1b) { mode = 0; quit_requested = false; }
    else if (ascii == 0x08 || ascii == 0x7f) { const size_t n = strlen(pbuf); if (n) pbuf[n - 1] = '\0'; }
    else if (ascii >= 0x20 && ascii < 0x7f && strlen(pbuf) < sizeof(pbuf) - 2) {
      const size_t n = strlen(pbuf); pbuf[n] = ascii; pbuf[n + 1] = '\0';
    }
    if (pending == 99) { pending = 0; return true; }
    return false;
  }

  const int lower = tolower(static_cast<unsigned char>(ascii));
  if (ctrl && lower) {
    switch (lower) {
      case 's': DoSave(); break;
      case 'o': if (modified) { mode = 5; pending = 2; } else { mode = 2; pbuf[0] = '\0'; } break;
      case 'n': if (modified) { mode = 5; pending = 1; } else NewFile(); break;
      case 'q': if (modified) mode = 4; else return true; break;
      case 'f': mode = 3; pbuf[0] = '\0'; break;
      case 'g': FindNext(); break;
      case 'z': Undo(); break;
      case 'y': Redo(); break;
    }
    return false;
  }

  bool horizontal = true;
  switch (keycode) {
    case 0x50: if (cur > 0) cur = PrevChar(cur); break;                     // ←
    case 0x4f: if (cur < len) cur += CharLenAt(cur); break;                 // →
    case 0x52: MoveVertical(-1); horizontal = false; break;                 // ↑
    case 0x51: MoveVertical(1); horizontal = false; break;                  // ↓
    case 0x4b: MoveVertical(-kRows); horizontal = false; break;             // PageUp
    case 0x4e: MoveVertical(kRows); horizontal = false; break;              // PageDown
    case 0x4a: cur = LineStart(cur); break;                                 // Home
    case 0x4d: cur = LineEnd(cur); break;                                   // End
    case 0x4c: DeleteAt(cur); break;                                        // Delete
    case 0x3c: FindNext(); break;                                           // F3
    default: {
      horizontal = false;
      if (ascii == 0x08) {                                                   // Backspace
        if (cur > 0) { const size_t p = PrevChar(cur); cur = p; DeleteAt(p); }
        horizontal = true;
      } else if (ascii == '\n' || ascii == '\r') {
        Insert("\n", 1); horizontal = true;
      } else if (ascii == '\t') {
        Insert("    ", 4); horizontal = true;
      } else if (ascii >= 0x20 && ascii < 0x7f) {
        Insert(&ascii, 1); horizontal = true;
      }
    }
  }
  if (horizontal) want_x = -1;
  return false;
}

void OnClick(int x, int y) {
  if (y < kTextY || y >= kTextY + kRows * kRowH || x < kGutter) return;
  const int line = top_line + (y - kTextY) / kRowH;
  if (line >= TotalLines()) { cur = len; return; }
  const size_t ls = OffsetOfLine(line);
  cur = OffsetAtX(ls, x - kTextX + hscroll);
  want_x = -1;
}

}  // namespace

int main(int argc, char** argv) {
  auto [layer_id, err] = SyscallOpenWindow(kWinW, kWinH, 10, 10, "Editor");
  if (err) return err;
  layer = layer_id;
  if (argc >= 2) {
    if (!LoadFile(argv[1])) {          // 無ければ、その名前の新規ファイルとして始める
      snprintf(path, sizeof(path), "%s", argv[1]);
      has_path = true;
      DetectLang();
      SetMsg("new file");
    }
  }
  Draw();

  AppEvent ev[1];
  bool done = false;
  while (!done) {
    auto [n, e] = SyscallReadEvent(ev, 1);
    if (e) break;
    switch (ev[0].type) {
      case AppEvent::kQuit:
        if (modified) { mode = 4; break; }
        done = true;
        continue;
      case AppEvent::kMouseButton:
        if (mode == 0 && ev[0].arg.mouse_button.press && ev[0].arg.mouse_button.button == 0) {
          OnClick(ev[0].arg.mouse_button.x, ev[0].arg.mouse_button.y);
        }
        break;
      case AppEvent::kKeyPush:
        if (OnKey(ev[0].arg.keypush.modifier, ev[0].arg.keypush.keycode,
                  ev[0].arg.keypush.ascii, ev[0].arg.keypush.press)) {
          done = true;
          continue;
        }
        break;
      default:
        continue;
    }
    Draw();
  }
  SyscallCloseWindow(layer);
  return 0;
}

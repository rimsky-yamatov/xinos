#include "syscall.hpp"
#include "path.hpp"
#include "usb/classdriver/keyboard.hpp"
#include "mouse.hpp"
#include "desktop.hpp"
#include "persist.hpp"
#include "fsops.hpp"

#include <array>
#include <cstdint>
#include <cerrno>
#include <cmath>
#include <fcntl.h>

#include "asmfunc.h"
#include "msr.hpp"
#include "logger.hpp"
#include "task.hpp"
#include "terminal.hpp"
#include "font.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "app_event.hpp"

namespace syscall {
  struct Result {
    uint64_t value;
    int error;
  };

#define SYSCALL(name) \
  Result name( \
      uint64_t arg1, uint64_t arg2, uint64_t arg3, \
      uint64_t arg4, uint64_t arg5, uint64_t arg6)

SYSCALL(LogString) {
  if (arg1 != kError && arg1 != kWarn && arg1 != kInfo && arg1 != kDebug) {
    return { 0, EPERM };
  }
  const char* s = reinterpret_cast<const char*>(arg2);
  const auto len = strlen(s);
  if (len > 1024) {
    return { 0, E2BIG };
  }
  Log(static_cast<LogLevel>(arg1), "%s", s);
  return { len, 0 };
}

SYSCALL(PutString) {
  const auto fd = arg1;
  const char* s = reinterpret_cast<const char*>(arg2);
  const auto len = arg3;
  if (len > 1024) {
    return { 0, E2BIG };
  }

  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  if (fd < 0 || task.Files().size() <= fd || !task.Files()[fd]) {
    return { 0, EBADF };
  }
  return { task.Files()[fd]->Write(s, len), 0 };
}

SYSCALL(Exit) {
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");
  return { task.OSStackPointer(), static_cast<int>(arg1) };
}

SYSCALL(OpenWindow) {
  const int w = arg1, h = arg2, x = arg3, y = arg4;
  const auto title = reinterpret_cast<const char*>(arg5);
  const auto win = std::make_shared<ToplevelWindow>(
      w, h, screen_config.pixel_format, title);

  __asm__("cli");
  const auto layer_id = layer_manager->NewLayer()
    .SetWindow(win)
    .SetDraggable(true)
    .Move({x, y})
    .ID();
  active_layer->Activate(layer_id);

  const auto task_id = task_manager->CurrentTask().ID();
  layer_task_map->insert(std::make_pair(layer_id, task_id));
  __asm__("sti");

  return { layer_id, 0 };
}

namespace {
  template <class Func, class... Args>
  Result DoWinFunc(Func f, uint64_t layer_id_flags, Args... args) {
    const uint32_t layer_flags = layer_id_flags >> 32;
    const unsigned int layer_id = layer_id_flags & 0xffffffff;

    __asm__("cli");
    auto layer = layer_manager->FindLayer(layer_id);
    __asm__("sti");
    if (layer == nullptr) {
      return { 0, EBADF };
    }

    const auto res = f(*layer->GetWindow(), args...);
    if (res.error) {
      return res;
    }

    if ((layer_flags & 1) == 0) {
      __asm__("cli");
      layer_manager->Draw(layer_id);
      __asm__("sti");
    }

    return res;
  }
}

SYSCALL(WinWriteString) {
  return DoWinFunc(
      [](Window& win,
         int x, int y, uint32_t color, const char* s) {
        WriteString(*win.Writer(), {x, y}, s, ToColor(color));
        return Result{ 0, 0 };
      }, arg1, arg2, arg3, arg4, reinterpret_cast<const char*>(arg5));
}

SYSCALL(WinFillRectangle) {
  return DoWinFunc(
      [](Window& win,
         int x, int y, int w, int h, uint32_t color) {
        FillRectangle(*win.Writer(), {x, y}, {w, h}, ToColor(color));
        return Result{ 0, 0 };
      }, arg1, arg2, arg3, arg4, arg5, arg6);
}

SYSCALL(GetCurrentTick) {
  return { timer_manager->CurrentTick(), kTimerFreq };
}

SYSCALL(WinRedraw) {
  return DoWinFunc(
      [](Window&) {
        return Result{ 0, 0 };
      }, arg1);
}

SYSCALL(WinDrawLine) {
  return DoWinFunc(
      [](Window& win,
         int x0, int y0, int x1, int y1, uint32_t color) {
        auto sign = [](int x) {
          return (x > 0) ? 1 : (x < 0) ? -1 : 0;
        };
        const int dx = x1 - x0 + sign(x1 - x0);
        const int dy = y1 - y0 + sign(y1 - y0);

        if (dx == 0 && dy == 0) {
          win.Writer()->Write({x0, y0}, ToColor(color));
          return Result{ 0, 0 };
        }

        const auto floord = static_cast<double(*)(double)>(floor);
        const auto ceild = static_cast<double(*)(double)>(ceil);

        if (abs(dx) >= abs(dy)) {
          if (dx < 0) {
            std::swap(x0, x1);
            std::swap(y0, y1);
          }
          const auto roundish = y1 >= y0 ? floord : ceild;
          const double m = static_cast<double>(dy) / dx;
          for (int x = x0; x <= x1; ++x) {
            const int y = roundish(m * (x - x0) + y0);
            win.Writer()->Write({x, y}, ToColor(color));
          }
        } else {
          if (dy < 0) {
            std::swap(x0, x1);
            std::swap(y0, y1);
          }
          const auto roundish = x1 >= x0 ? floord : ceild;
          const double m = static_cast<double>(dx) / dy;
          for (int y = y0; y <= y1; ++y) {
            const int x = roundish(m * (y - y0) + x0);
            win.Writer()->Write({x, y}, ToColor(color));
          }
        }
        return Result{ 0, 0 };
      }, arg1, arg2, arg3, arg4, arg5, arg6);
}

SYSCALL(CloseWindow) {
  const unsigned int layer_id = arg1 & 0xffffffff;
  const auto err = CloseLayer(layer_id);
  if (err.Cause() == Error::kNoSuchEntry) {
    return { EBADF, 0 };
  }
  return { 0, 0 };
}

SYSCALL(ReadEvent) {
  if (arg1 < 0x8000'0000'0000'0000) {
    return { 0, EFAULT };
  }
  const auto app_events = reinterpret_cast<AppEvent*>(arg1);
  const size_t len = arg2;

  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");
  size_t i = 0;

  while (i < len) {
    __asm__("cli");
    auto msg = task.ReceiveMessage();
    if (!msg && i == 0) {
      task.Sleep();
      continue;
    }
    __asm__("sti");

    if (!msg) {
      break;
    }

    switch (msg->type) {
    case Message::kKeyPush:
      if (msg->arg.keyboard.keycode == 20 /* Q key */ &&
          msg->arg.keyboard.modifier & (kLControlBitMask | kRControlBitMask)) {
        app_events[i].type = AppEvent::kQuit;
        ++i;
      } else {
        app_events[i].type = AppEvent::kKeyPush;
        app_events[i].arg.keypush.modifier = msg->arg.keyboard.modifier;
        app_events[i].arg.keypush.keycode = msg->arg.keyboard.keycode;
        app_events[i].arg.keypush.ascii = msg->arg.keyboard.ascii;
        app_events[i].arg.keypush.press = msg->arg.keyboard.press;
        ++i;
      }
      break;
    case Message::kMouseMove:
      app_events[i].type = AppEvent::kMouseMove;
      app_events[i].arg.mouse_move.x = msg->arg.mouse_move.x;
      app_events[i].arg.mouse_move.y = msg->arg.mouse_move.y;
      app_events[i].arg.mouse_move.dx = msg->arg.mouse_move.dx;
      app_events[i].arg.mouse_move.dy = msg->arg.mouse_move.dy;
      app_events[i].arg.mouse_move.buttons = msg->arg.mouse_move.buttons;
      ++i;
      break;
    case Message::kMouseButton:
      app_events[i].type = AppEvent::kMouseButton;
      app_events[i].arg.mouse_button.x = msg->arg.mouse_button.x;
      app_events[i].arg.mouse_button.y = msg->arg.mouse_button.y;
      app_events[i].arg.mouse_button.press = msg->arg.mouse_button.press;
      app_events[i].arg.mouse_button.button = msg->arg.mouse_button.button;
      ++i;
      break;
    case Message::kTimerTimeout:
      if (msg->arg.timer.value < 0) {
        app_events[i].type = AppEvent::kTimerTimeout;
        app_events[i].arg.timer.timeout = msg->arg.timer.timeout;
        app_events[i].arg.timer.value = -msg->arg.timer.value;
        ++i;
      }
      break;
    case Message::kWindowClose:
      app_events[i].type = AppEvent::kQuit;
      ++i;
      break;
    case Message::kDrop:
      app_events[i].type = AppEvent::kDrop;
      app_events[i].arg.drop.x = msg->arg.drop.x;
      app_events[i].arg.drop.y = msg->arg.drop.y;
      ++i;
      break;
    default:
      Log(kInfo, "uncaught event type: %u\n", msg->type);
    }
  }

  return { i, 0 };
}

SYSCALL(CreateTimer) {
  const unsigned int mode = arg1;
  const int timer_value = arg2;
  if (timer_value <= 0) {
    return { 0, EINVAL };
  }

  __asm__("cli");
  const uint64_t task_id = task_manager->CurrentTask().ID();
  __asm__("sti");

  unsigned long timeout = arg3 * kTimerFreq / 1000;
  if (mode & 1) { // relative
    timeout += timer_manager->CurrentTick();
  }

  __asm__("cli");
  timer_manager->AddTimer(Timer{timeout, -timer_value, task_id});
  __asm__("sti");
  return { timeout * 1000 / kTimerFreq, 0 };
}

namespace {
  size_t AllocateFD(Task& task) {
    const size_t num_files = task.Files().size();
    for (size_t i = 0; i < num_files; ++i) {
      if (!task.Files()[i]) {
        return i;
      }
    }
    task.Files().emplace_back();
    return num_files;
  }

  std::pair<fat::DirectoryEntry*, int> CreateFile(const char* path) {
    auto [ file, err ] = fat::CreateFile(path);
    switch (err.Cause()) {
    case Error::kIsDirectory: return { file, EISDIR };
    case Error::kNoSuchEntry: return { file, ENOENT };
    case Error::kNoEnoughMemory: return { file, ENOSPC };
    default: return { file, 0 };
    }
  }
} // namespace

SYSCALL(OpenFile) {
  const char* path = reinterpret_cast<const char*>(arg1);
  const int flags = arg2;
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  if (strcmp(path, "@stdin") == 0) {
    return { 0, 0 };
  }

  char abs_path[256];
  if (!path::Resolve(task.Cwd(), path, abs_path, sizeof(abs_path))) {
    return { 0, ENOENT };
  }
  auto [ file, post_slash ] = fat::FindFile(abs_path);
  if (file == nullptr) {
    if ((flags & O_CREAT) == 0) {
      return { 0, ENOENT };
    }
    auto [ new_file, err ] = CreateFile(abs_path);
    if (err) {
      return { 0, err };
    }
    file = new_file;
  } else if (file->attr != fat::Attribute::kDirectory && post_slash) {
    return { 0, ENOENT };
  }

  size_t fd = AllocateFD(task);
  task.Files()[fd] = std::make_unique<fat::FileDescriptor>(*file);
  return { fd, 0 };
}

SYSCALL(ReadFile) {
  const int fd = arg1;
  void* buf = reinterpret_cast<void*>(arg2);
  size_t count = arg3;
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  if (fd < 0 || task.Files().size() <= fd || !task.Files()[fd]) {
    return { 0, EBADF };
  }
  return { task.Files()[fd]->Read(buf, count), 0 };
}

SYSCALL(DemandPages) {
  const size_t num_pages = arg1;
  // const int flags = arg2;
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  const uint64_t dp_end = task.DPagingEnd();
  task.SetDPagingEnd(dp_end + 4096 * num_pages);
  return { dp_end, 0 };
}

SYSCALL(MapFile) {
  const int fd = arg1;
  size_t* file_size = reinterpret_cast<size_t*>(arg2);
  // const int flags = arg3;
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  if (fd < 0 || task.Files().size() <= fd || !task.Files()[fd]) {
    return { 0, EBADF };
  }

  *file_size = task.Files()[fd]->Size();
  const uint64_t vaddr_end = task.FileMapEnd();
  const uint64_t vaddr_begin = (vaddr_end - *file_size) & 0xffff'ffff'ffff'f000;
  task.SetFileMapEnd(vaddr_begin);
  task.FileMaps().push_back(FileMapping{fd, vaddr_begin, vaddr_end});
  return { vaddr_begin, 0 };
}

SYSCALL(ReadDir) {
  const char* path = reinterpret_cast<const char*>(arg1);
  const int index = arg2;
  auto* out = reinterpret_cast<fsops::DirInfo*>(arg3);
  auto& task = task_manager->CurrentTask();
  char abs_path[256];
  if (!path::Resolve(task.Cwd(), path, abs_path, sizeof(abs_path))) {
    return { 0, ENOENT };
  }
  __asm__("cli");
  const bool ok = fsops::ReadDir(abs_path, index, out);
  __asm__("sti");
  return ok ? Result{ 1, 0 } : Result{ 0, ENOENT };
}

namespace {
  int ErrnoOf(const Error& err) {
    switch (err.Cause()) {
    case Error::kSuccess: return 0;
    case Error::kNotEmpty: return ENOTEMPTY;
    case Error::kNoSuchEntry: return ENOENT;
    case Error::kAlreadyExists: return EEXIST;
    case Error::kIsDirectory: return EISDIR;
    case Error::kNotDirectory: return ENOTDIR;
    case Error::kInvalidFile: return EINVAL;
    case Error::kNoEnoughMemory: return ENOSPC;
    default: return EIO;
    }
  }
}

// op: 1=mkdir 2=remove 3=move 4=trash 5=empty-trash 6=restore(name) 7=remove-recursive
SYSCALL(FsOp) {
  const int op = arg1;
  const char* p1 = reinterpret_cast<const char*>(arg2);
  const char* p2 = reinterpret_cast<const char*>(arg3);
  auto& task = task_manager->CurrentTask();
  char a1[256] = "", a2[256] = "";
  if (p1 && p1[0] && op != 6 && !path::Resolve(task.Cwd(), p1, a1, sizeof(a1))) {
    return { 0, ENOENT };
  }
  if (p2 && p2[0] && !path::Resolve(task.Cwd(), p2, a2, sizeof(a2))) {
    return { 0, ENOENT };
  }
  if ((op == 1 || op == 2 || op == 3 || op == 4 || op == 7) && strcmp(a1, "/") == 0) {
    return { 0, EINVAL };
  }

  Error err = MAKE_ERROR(Error::kSuccess);
  __asm__("cli");
  switch (op) {
  case 1: err = fat::CreateDirectory(a1).error; break;
  case 2: err = fat::RemoveEntry(a1); break;
  case 3: err = fsops::Move(a1, a2); break;
  case 4: err = fsops::Trash(a1); break;
  case 5: err = fsops::EmptyTrash(); break;
  case 6: err = fsops::Restore(p1 ? p1 : ""); break;
  case 7: err = fsops::RemoveRecursive(a1); break;
  default: err = MAKE_ERROR(Error::kNotImplemented); break;
  }
  __asm__("sti");
  persist::Sync();       // 変更を永続ディスクへ反映
  desktop::RefreshTrash();
  return { 0, ErrnoOf(err) };
}

// flags: bit0 = 端末ウィンドウを表示する
SYSCALL(Launch) {
  const char* command = reinterpret_cast<const char*>(arg1);
  const bool show_terminal = arg2 & 1;
  const char* cwd = reinterpret_cast<const char*>(arg3);
  __asm__("cli");
  LaunchTerminalCommand(command, show_terminal, cwd && cwd[0] ? cwd : nullptr);
  __asm__("sti");
  return { 0, 0 };
}

// 32bit ARGB の画像をウィンドウに描く(alpha=0 は透過、中間値は背景とブレンド)
SYSCALL(WinBlit) {
  return DoWinFunc(
      [](Window& win, int x, int y, int w, int h, const uint32_t* px) {
        for (int j = 0; j < h; ++j) {
          for (int i = 0; i < w; ++i) {
            const uint32_t c = px[j * w + i];
            const unsigned a = c >> 24;
            const Vector2D<int> p{x + i, y + j};
            if (a == 0 || p.x < 0 || p.y < 0 ||
                p.x >= win.Width() || p.y >= win.Height()) {
              continue;
            }
            PixelColor col{static_cast<uint8_t>(c >> 16), static_cast<uint8_t>(c >> 8),
                           static_cast<uint8_t>(c)};
            if (a < 255) {
              const auto& bg = win.At(p);
              col.r = (col.r * a + bg.r * (255 - a)) / 255;
              col.g = (col.g * a + bg.g * (255 - a)) / 255;
              col.b = (col.b * a + bg.b * (255 - a)) / 255;
            }
            win.Writer()->Write(p, col);
          }
        }
        return Result{ 0, 0 };
      }, arg1, arg2, arg3, arg4, arg5, reinterpret_cast<const uint32_t*>(arg6));
}

namespace {
  constexpr size_t kClipMax = 128 * 1024;
  char clipboard[kClipMax];
  size_t clip_len = 0;
  int clip_kind = 0;  // 0: テキスト, 1: ファイル(Files アプリ用)
}

// クリップボードに kind と内容を書く。
SYSCALL(ClipSet) {
  const int kind = arg1;
  const void* buf = reinterpret_cast<const void*>(arg2);
  const size_t len = arg3;
  if (len > kClipMax) {
    return { 0, EFBIG };
  }
  __asm__("cli");
  if (len > 0) {
    memcpy(clipboard, buf, len);
  }
  clip_len = len;
  clip_kind = kind;
  __asm__("sti");
  return { len, 0 };
}

// クリップボードの内容を buf(cap バイトまで)へ読む。kind_out には種類が入る。
SYSCALL(ClipGet) {
  int* kind_out = reinterpret_cast<int*>(arg1);
  void* buf = reinterpret_cast<void*>(arg2);
  const size_t cap = arg3;
  __asm__("cli");
  const size_t n = clip_len < cap ? clip_len : cap;
  if (n > 0) {
    memcpy(buf, clipboard, n);
  }
  if (kind_out) {
    *kind_out = clip_kind;
  }
  __asm__("sti");
  return { n, 0 };
}

// 修飾キー(Ctrl/Shift など)の現在の状態。bit0 LCtrl, bit1 LShift, bit4 RCtrl, bit5 RShift
SYSCALL(GetModifiers) {
  return { usb::g_keyboard_modifier, 0 };
}

// ドラッグ&ドロップ: payload を、マウスカーソルの位置に落とす。1: ゴミ箱へ移した 2: アプリへ配送 0: 受け手なし
SYSCALL(DragDrop) {
  const char* payload = reinterpret_cast<const char*>(arg1);
  __asm__("cli");
  const int r = desktop::Drop(payload, CurrentMousePosition());
  __asm__("sti");
  if (r == 1) {
    persist::Sync();
  }
  return { static_cast<uint64_t>(r), 0 };
}

// 直前に落とされたペイロードを buf(cap バイトまで)へ読む
SYSCALL(DragGet) {
  char* buf = reinterpret_cast<char*>(arg1);
  const size_t cap = arg2;
  const char* p = desktop::DropPayload();
  size_t n = strlen(p);
  if (cap == 0) return { 0, EINVAL };
  if (n > cap - 1) n = cap - 1;
  memcpy(buf, p, n);
  buf[n] = '\0';
  return { n, 0 };
}

SYSCALL(IsTerminal) {
  const int fd = arg1;
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  if (fd < 0 || task.Files().size() <= fd || !task.Files()[fd]) {
    return { 0, EBADF };
  }

  return { task.Files()[fd]->IsTerminal(), 0 };
}

#undef SYSCALL

} // namespace syscall

using SyscallFuncType = syscall::Result (uint64_t, uint64_t, uint64_t,
                                         uint64_t, uint64_t, uint64_t);
extern "C" std::array<SyscallFuncType*, 0x1a> syscall_table{
  /* 0x00 */ syscall::LogString,
  /* 0x01 */ syscall::PutString,
  /* 0x02 */ syscall::Exit,
  /* 0x03 */ syscall::OpenWindow,
  /* 0x04 */ syscall::WinWriteString,
  /* 0x05 */ syscall::WinFillRectangle,
  /* 0x06 */ syscall::GetCurrentTick,
  /* 0x07 */ syscall::WinRedraw,
  /* 0x08 */ syscall::WinDrawLine,
  /* 0x09 */ syscall::CloseWindow,
  /* 0x0a */ syscall::ReadEvent,
  /* 0x0b */ syscall::CreateTimer,
  /* 0x0c */ syscall::OpenFile,
  /* 0x0d */ syscall::ReadFile,
  /* 0x0e */ syscall::DemandPages,
  /* 0x0f */ syscall::MapFile,
  /* 0x10 */ syscall::IsTerminal,
  /* 0x11 */ syscall::ReadDir,
  /* 0x12 */ syscall::FsOp,
  /* 0x13 */ syscall::Launch,
  /* 0x14 */ syscall::WinBlit,
  /* 0x15 */ syscall::ClipSet,
  /* 0x16 */ syscall::ClipGet,
  /* 0x17 */ syscall::GetModifiers,
  /* 0x18 */ syscall::DragDrop,
  /* 0x19 */ syscall::DragGet,
};

void InitializeSyscall() {
  WriteMSR(kIA32_EFER, 0x0501u);
  WriteMSR(kIA32_LSTAR, reinterpret_cast<uint64_t>(SyscallEntry));
  WriteMSR(kIA32_STAR, static_cast<uint64_t>(8) << 32 |
                       static_cast<uint64_t>(16 | 3) << 48);
  WriteMSR(kIA32_FMASK, 0);
}

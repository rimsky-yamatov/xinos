/**
 * @file main.cpp
 *
 * カーネル本体のプログラムを書いたファイル．
 */

#include <cstdint>
#include <cstddef>
#include <cstdio>

#include <deque>
#include <limits>
#include <numeric>
#include <vector>

#include "frame_buffer_config.hpp"
#include "memory_map.hpp"
#include "graphics.hpp"
#include "mouse.hpp"
#include "font.hpp"
#include "console.hpp"
#include "pci.hpp"
#include "logger.hpp"
#include "usb/xhci/xhci.hpp"
#include "interrupt.hpp"
#include "asmfunc.h"
#include "segment.hpp"
#include "paging.hpp"
#include "memory_manager.hpp"
#include "window.hpp"
#include "layer.hpp"
#include "message.hpp"
#include "timer.hpp"
#include "acpi.hpp"
#include "persist.hpp"
#include "splash.hpp"
#include "desktop.hpp"
#include "usb/classdriver/msc.hpp"
#include "keyboard.hpp"
#include "task.hpp"
#include "terminal.hpp"
#include "fat.hpp"
#include "syscall.hpp"
#include "uefi.hpp"

namespace {
// 何も描かない PixelWriter(起動画面の間コンソールを黙らせる)
class NullWriter : public PixelWriter {
 public:
  void Write(Vector2D<int>, const PixelColor&) override {}
  int Width() const override { return 0; }
  int Height() const override { return 0; }
};
}

__attribute__((format(printf, 1, 2))) int printk(const char* format, ...) {
  va_list ap;
  int result;
  char s[1024];

  va_start(ap, format);
  result = vsprintf(s, format, ap);
  va_end(ap);

  console->PutString(s);
  return result;
}

std::shared_ptr<ToplevelWindow> main_window;
unsigned int main_window_layer_id;
void InitializeMainWindow() {
  main_window = std::make_shared<ToplevelWindow>(
      160, 52, screen_config.pixel_format, "Hello Window");

  main_window_layer_id = layer_manager->NewLayer()
    .SetWindow(main_window)
    .SetDraggable(true)
    .Move({300, 100})
    .ID();

  layer_manager->UpDown(main_window_layer_id, std::numeric_limits<int>::max());
}

std::shared_ptr<ToplevelWindow> text_window;
unsigned int text_window_layer_id;
void InitializeTextWindow() {
  const int win_w = 160;
  const int win_h = 52;

  text_window = std::make_shared<ToplevelWindow>(
      win_w, win_h, screen_config.pixel_format, "Text Box Test");
  DrawTextbox(*text_window->InnerWriter(), {0, 0}, text_window->InnerSize());

  text_window_layer_id = layer_manager->NewLayer()
    .SetWindow(text_window)
    .SetDraggable(true)
    .Move({500, 100})
    .ID();

  layer_manager->UpDown(text_window_layer_id, std::numeric_limits<int>::max());
}

int text_window_index;

void DrawTextCursor(bool visible) {
  const auto color = visible ? ToColor(0) : ToColor(0xffffff);
  const auto pos = Vector2D<int>{4 + 8*text_window_index, 5};
  FillRectangle(*text_window->InnerWriter(), pos, {7, 15}, color);
}

void InputTextWindow(char c) {
  if (c == 0) {
    return;
  }

  auto pos = []() { return Vector2D<int>{4 + 8*text_window_index, 6}; };

  const int max_chars = (text_window->InnerSize().x - 8) / 8 - 1;
  if (c == '\b' && text_window_index > 0) {
    DrawTextCursor(false);
    --text_window_index;
    FillRectangle(*text_window->InnerWriter(), pos(), {8, 16}, ToColor(0xffffff));
    DrawTextCursor(true);
  } else if (c >= ' ' && text_window_index < max_chars) {
    DrawTextCursor(false);
    WriteAscii(*text_window->InnerWriter(), pos(), c, ToColor(0));
    ++text_window_index;
    DrawTextCursor(true);
  }

  layer_manager->Draw(text_window_layer_id);
}

alignas(16) uint8_t kernel_main_stack[1024 * 1024];

// デスクトップの右下（タスクバーの右端）に現在時刻を表示する
void TaskWallclock(uint64_t task_id, int64_t data) {
  __asm__("cli");
  Task& task = task_manager->CurrentTask();
  auto clock_window = std::make_shared<Window>(
      8 * 10, 16 * 2, screen_config.pixel_format);
  const auto clock_window_layer_id = layer_manager->NewLayer()
    .SetWindow(clock_window)
    .SetDraggable(false)
    .Move(ScreenSize() - clock_window->Size() - Vector2D<int>{4, 8})
    .ID();
  layer_manager->UpDown(clock_window_layer_id, 2);
  __asm__("sti");

  auto draw_current_time = [&]() {
    EFI_TIME t;
    uefi_rt->GetTime(&t, nullptr);

    FillRectangle(*clock_window->Writer(),
                  {0, 0}, clock_window->Size(), {0, 0, 0});

    char s[64];
    sprintf(s, "%04d-%02d-%02d", t.Year, t.Month, t.Day);
    WriteString(*clock_window->Writer(), {0, 0}, s, {255, 255, 255});
    sprintf(s, "%02d:%02d:%02d", t.Hour, t.Minute, t.Second);
    WriteString(*clock_window->Writer(), {0, 16}, s, {255, 255, 255});

    Message msg{Message::kLayer, task_id};
    msg.arg.layer.layer_id = clock_window_layer_id;
    msg.arg.layer.op = LayerOperation::Draw;

    __asm__("cli");
    task_manager->SendMessage(1, msg);
    __asm__("sti");
  };

  draw_current_time();
  timer_manager->AddTimer(
      Timer{timer_manager->CurrentTick(), 1, task_id});

  while (true) {
    __asm__("cli");
    auto msg = task.ReceiveMessage();
    if (!msg) {
      task.Sleep();
      __asm__("sti");
      continue;
    }
    __asm__("sti");

    if (msg->type == Message::kTimerTimeout) {
      draw_current_time();
      timer_manager->AddTimer(
          Timer{msg->arg.timer.timeout + kTimerFreq, 1, task_id});
    }
  }
}

extern "C" void KernelMainNewStack(
    const FrameBufferConfig& frame_buffer_config_ref,
    const MemoryMap& memory_map_ref,
    const acpi::RSDP& acpi_table,
    void* volume_image,
    EFI_RUNTIME_SERVICES* rt) {
  MemoryMap memory_map{memory_map_ref};
  uefi_rt = rt;

  InitializeGraphics(frame_buffer_config_ref);
  InitializeConsole();

  // 起動画面を出している間はコンソールの出力を画面に出さない(後で Refresh で表示される)
  static NullWriter null_writer;
  console->SetWriter(&null_writer);
  acpi::Initialize(acpi_table);
  splash::Show();

  printk("Welcome to XinOS!\n");
  SetLogLevel(kWarn);

  InitializeSegmentation();
  InitializePaging();
  InitializeMemoryManager(memory_map);
  InitializeTSS();
  InitializeInterrupt();

  fat::Initialize(volume_image);
  InitializeFont();
  InitializePCI();

  // 永続ディスクがあれば、そのFATボリュームをルートとして使う
  if (persist::Mount()) {
    fat::Initialize(persist::Volume());
    printk("persistent disk: %lu MiB mounted\n", persist::VolumeBytes() >> 20);
    desktop::Reload();  // 永続ボリュームのショートカットに切り替える
  }

  splash::RunUntil(4000);          // 以降のレイヤー初期化などを含めて、起動画面は約5秒
  console->SetWriter(screen_writer);

  InitializeLayer();
  InitializeMainWindow();
  InitializeTextWindow();
  layer_manager->Draw({{0, 0}, ScreenSize()});

  InitializeLAPICTimer();

  const int kTextboxCursorTimer = 1;
  const int kTimer05Sec = static_cast<int>(kTimerFreq * 0.5);
  timer_manager->AddTimer(Timer{kTimer05Sec, kTextboxCursorTimer, 1});
  const int kTaskbarTimer = 0x5441;
  const int kTaskbarPeriod = static_cast<int>(kTimerFreq / 5);
  timer_manager->AddTimer(Timer{kTaskbarPeriod, kTaskbarTimer, 1});
  const int kSyncTimer = 0x5359;
  const int kSyncPeriod = static_cast<int>(kTimerFreq * 2);
  timer_manager->AddTimer(Timer{kSyncPeriod, kSyncTimer, 1});
  bool textbox_cursor_visible = false;

  InitializeSyscall();

  InitializeTask();
  Task& main_task = task_manager->CurrentTask();

  usb::xhci::Initialize();
  InitializeKeyboard();
  InitializeMouse();

  // NVMe/SATA/virtio に永続ディスクが無ければ、USBストレージの認識を少し待つ
  if (!persist::IsMounted()) {
    const unsigned long deadline = timer_manager->CurrentTick() + kTimerFreq * 5 / 2;
    while (timer_manager->CurrentTick() < deadline) {
      usb::xhci::ProcessEvents();
      if (usb::msc::ProbePending() > 0) {
        break;
      }
    }
    if (persist::Mount()) {
      fat::Initialize(persist::Volume());
      printk("persistent disk: %lu MiB mounted\n", persist::VolumeBytes() >> 20);
    }
  }

  app_loads = new std::map<fat::DirectoryEntry*, AppLoadInfo>;
  task_manager->NewTask()
    .InitContext(TaskTerminal, 0)
    .Wakeup();

  task_manager->NewTask()
    .InitContext(TaskWallclock, 0)
    .Wakeup();

  char str[128];

  while (true) {
    __asm__("cli");
    const auto tick = timer_manager->CurrentTick();
    __asm__("sti");

    sprintf(str, "%010lu", tick);
    FillRectangle(*main_window->InnerWriter(), {20, 4}, {8 * 10, 16}, {0xc6, 0xc6, 0xc6});
    WriteString(*main_window->InnerWriter(), {20, 4}, str, {0, 0, 0});
    layer_manager->Draw(main_window_layer_id);

    __asm__("cli");
    auto msg = main_task.ReceiveMessage();
    if (!msg) {
      main_task.Sleep();
      __asm__("sti");
      continue;
    }

    __asm__("sti");

    switch (msg->type) {
    case Message::kInterruptXHCI:
      usb::xhci::ProcessEvents();
      break;
    case Message::kTimerTimeout:
      if (msg->arg.timer.value == kTextboxCursorTimer) {
        __asm__("cli");
        timer_manager->AddTimer(
            Timer{msg->arg.timer.timeout + kTimer05Sec, kTextboxCursorTimer, 1});
        __asm__("sti");
        textbox_cursor_visible = !textbox_cursor_visible;
        DrawTextCursor(textbox_cursor_visible);
        layer_manager->Draw(text_window_layer_id);
      } else if (msg->arg.timer.value == kSyncTimer) {
        // ファイルが変更されていたら、2秒ごとに永続ディスクへ書き戻す
        __asm__("cli");
        timer_manager->AddTimer(Timer{msg->arg.timer.timeout + kSyncPeriod, kSyncTimer, 1});
        __asm__("sti");
        if (persist::TakeDirty()) {
          persist::Sync();
        }
      } else if (msg->arg.timer.value == kTaskbarTimer) {
        __asm__("cli");
        timer_manager->AddTimer(
            Timer{msg->arg.timer.timeout + kTaskbarPeriod, kTaskbarTimer, 1});
        __asm__("sti");
        desktop::UpdateTaskbar();
      }
      break;
    case Message::kKeyPush:
      if (auto act = active_layer->GetActive(); act == text_window_layer_id) {
        if (msg->arg.keyboard.press) {
          InputTextWindow(msg->arg.keyboard.ascii);
        }
      } else if (msg->arg.keyboard.press &&
                 msg->arg.keyboard.keycode == 59 /* F2 */) {
        task_manager->NewTask()
          .InitContext(TaskTerminal, 0)
          .Wakeup();
      } else {
        __asm__("cli");
        auto task_it = layer_task_map->find(act);
        __asm__("sti");
        if (task_it != layer_task_map->end()) {
          __asm__("cli");
          task_manager->SendMessage(task_it->second, *msg);
          __asm__("sti");
        } else {
          printk("key push not handled: keycode %02x, ascii %02x\n",
              msg->arg.keyboard.keycode,
              msg->arg.keyboard.ascii);
        }
      }
      break;
    case Message::kLayer:
      ProcessLayerMessage(*msg);
      __asm__("cli");
      task_manager->SendMessage(msg->src_task, Message{Message::kLayerFinish});
      __asm__("sti");
      break;
    default:
      Log(kError, "Unknown message type: %d\n", msg->type);
    }
  }
}

extern "C" void __cxa_pure_virtual() {
  while (1) __asm__("hlt");
}

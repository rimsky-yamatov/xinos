#pragma once

#ifdef __cplusplus
extern "C" {
#endif

struct AppEvent {
  enum Type {
    kQuit,
    kMouseMove,
    kMouseButton,
    kTimerTimeout,
    kKeyPush,
    kDrop,
  } type;

  union {
    struct {
      int x, y;
      int dx, dy;
      uint8_t buttons;
    } mouse_move;

    struct {
      int x, y;
      int press; // 1: press, 0: release
      int button;
    } mouse_button;

    struct {
      unsigned long timeout;
      int value;
    } timer;

    struct {
      uint8_t modifier;
      uint8_t keycode;
      char ascii;
      int press; // 1: press, 0: release
    } keypush;

    struct {
      int x, y; // ドロップされた位置(ウィンドウ内の座標)。内容は SyscallDragGet で取る
    } drop;
  } arg;
};

#ifdef __cplusplus
} // extern "C"
#endif

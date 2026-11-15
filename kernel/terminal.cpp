#include "terminal.hpp"
#include "persist.hpp"
#include "path.hpp"
#include "fsops.hpp"
#include "desktop.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <vector>

#include "font.hpp"
#include "layer.hpp"
#include "pci.hpp"
#include "asmfunc.h"
#include "elf.hpp"
#include "memory_manager.hpp"
#include "paging.hpp"
#include "timer.hpp"
#include "keyboard.hpp"
#include "logger.hpp"
#include "uefi.hpp"
#include "usb/classdriver/cdc.hpp"
#include "usb/xhci/xhci.hpp"

namespace {

WithError<int> MakeArgVector(char* command, char* first_arg,
    char** argv, int argv_len, char* argbuf, int argbuf_len) {
  int argc = 0;
  int argbuf_index = 0;

  auto push_to_argv = [&](const char* s) {
    if (argc >= argv_len || argbuf_index >= argbuf_len) {
      return MAKE_ERROR(Error::kFull);
    }

    argv[argc] = &argbuf[argbuf_index];
    ++argc;
    strcpy(&argbuf[argbuf_index], s);
    argbuf_index += strlen(s) + 1;
    return MAKE_ERROR(Error::kSuccess);
  };

  if (auto err = push_to_argv(command)) {
    return { argc, err };
  }
  if (!first_arg) {
    return { argc, MAKE_ERROR(Error::kSuccess) };
  }

  char* p = first_arg;
  while (true) {
    while (isspace(p[0])) {
      ++p;
    }
    if (p[0] == 0) {
      break;
    }
    const char* arg = p;

    while (p[0] != 0 && !isspace(p[0])) {
      ++p;
    }
    // here: p[0] == 0 || isspace(p[0])
    const bool is_end = p[0] == 0;
    p[0] = 0;
    if (auto err = push_to_argv(arg)) {
      return { argc, err };
    }
    if (is_end) {
      break;
    }
    ++p;
  }

  return { argc, MAKE_ERROR(Error::kSuccess) };
}

Elf64_Phdr* GetProgramHeader(Elf64_Ehdr* ehdr) {
  return reinterpret_cast<Elf64_Phdr*>(
      reinterpret_cast<uintptr_t>(ehdr) + ehdr->e_phoff);
}

uintptr_t GetFirstLoadAddress(Elf64_Ehdr* ehdr) {
  auto phdr = GetProgramHeader(ehdr);
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;
    return phdr[i].p_vaddr;
  }
  return 0;
}

static_assert(kBytesPerFrame >= 4096);

WithError<uint64_t> CopyLoadSegments(Elf64_Ehdr* ehdr) {
  auto phdr = GetProgramHeader(ehdr);
  uint64_t last_addr = 0;
  for (int i = 0; i < ehdr->e_phnum; ++i) {
    if (phdr[i].p_type != PT_LOAD) continue;

    LinearAddress4Level dest_addr;
    dest_addr.value = phdr[i].p_vaddr;
    last_addr = std::max(last_addr, phdr[i].p_vaddr + phdr[i].p_memsz);
    const auto num_4kpages =
      ((phdr[i].p_vaddr & 4095) + phdr[i].p_memsz + 4095) / 4096;

    // setup pagemaps as readonly (writable = false)
    if (auto err = SetupPageMaps(dest_addr, num_4kpages, false)) {
      return { last_addr, err };
    }

    const auto src = reinterpret_cast<uint8_t*>(ehdr) + phdr[i].p_offset;
    const auto dst = reinterpret_cast<uint8_t*>(phdr[i].p_vaddr);
    memcpy(dst, src, phdr[i].p_filesz);
    memset(dst + phdr[i].p_filesz, 0, phdr[i].p_memsz - phdr[i].p_filesz);
  }
  return { last_addr, MAKE_ERROR(Error::kSuccess) };
}

WithError<uint64_t> LoadELF(Elf64_Ehdr* ehdr) {
  if (ehdr->e_type != ET_EXEC) {
    return { 0, MAKE_ERROR(Error::kInvalidFormat) };
  }

  const auto addr_first = GetFirstLoadAddress(ehdr);
  if (addr_first < 0xffff'8000'0000'0000) {
    return { 0, MAKE_ERROR(Error::kInvalidFormat) };
  }

  return CopyLoadSegments(ehdr);
}

WithError<PageMapEntry*> SetupPML4(Task& current_task) {
  auto pml4 = NewPageMap();
  if (pml4.error) {
    return pml4;
  }

  const auto current_pml4 = reinterpret_cast<PageMapEntry*>(GetCR3());
  memcpy(pml4.value, current_pml4, 256 * sizeof(uint64_t));

  const auto cr3 = reinterpret_cast<uint64_t>(pml4.value);
  SetCR3(cr3);
  current_task.Context().cr3 = cr3;
  return pml4;
}

Error FreePML4(Task& current_task) {
  const auto cr3 = current_task.Context().cr3;
  current_task.Context().cr3 = 0;
  ResetCR3();

  return FreePageMap(reinterpret_cast<PageMapEntry*>(cr3));
}

void PrintFileAttr(FileDescriptor& fd, const fat::DirectoryEntry& dir) {
  if ((uint8_t)dir.attr & (uint8_t)fat::Attribute::kDirectory) {
    PrintToFD(fd, "%10s", "<DIR>");
  } else {
    PrintToFD(fd, "%10lu", (unsigned long)dir.file_size);
  }
  char date[20], name[13];
  fat::FormatWriteTime(dir, date);
  fat::FormatName(dir, name);
  PrintToFD(fd, " %s %s\n", date, name);
}

void ListAllEntries(FileDescriptor& fd, uint32_t dir_cluster, bool verbose) {
  const auto kEntriesPerCluster =
    fat::bytes_per_cluster / sizeof(fat::DirectoryEntry);

  const bool multi_per_line = !verbose && fd.IsTerminal();
  int count = 0;
  while (dir_cluster != fat::kEndOfClusterchain) {
    auto dir = fat::GetSectorByCluster<fat::DirectoryEntry>(dir_cluster);

    for (int i = 0; i < kEntriesPerCluster; ++i) {
      if (dir[i].name[0] == 0x00) {
        if (multi_per_line && (count % 4) != 0) {
          PrintToFD(fd, "\n");
        }
        return;
      } else if (static_cast<uint8_t>(dir[i].name[0]) == 0xe5 ||
                 dir[i].name[0] == '.' ||
                 memcmp(dir[i].name, "RESTORE IDX", 11) == 0) {
        continue;
      } else if (dir[i].attr == fat::Attribute::kLongName ||
                 (static_cast<uint8_t>(dir[i].attr) & 0x08)) {
        continue;  // 長いファイル名エントリとボリュームラベルは表示しない
      }

      if (verbose) {
        PrintFileAttr(fd, dir[i]);
      } else {
        char name[13];
        fat::FormatName(dir[i], name);
        if (!multi_per_line) {
          PrintToFD(fd, "%s\n", name);
        } else {
          if (dir[i].attr == fat::Attribute::kDirectory) {
            PrintToFD(fd, "\033[94m%-14s\033[0m", name);
          } else {
            PrintToFD(fd, "%-14s", name);
          }
          ++count;
          if ((count % 4) == 0) {
            PrintToFD(fd, "\n");
          }
        }
      }
    }

    dir_cluster = fat::NextCluster(dir_cluster);
  }
}

WithError<AppLoadInfo> LoadApp(fat::DirectoryEntry& file_entry, Task& task) {
  PageMapEntry* temp_pml4;
  if (auto [ pml4, err ] = SetupPML4(task); err) {
    return { {}, err };
  } else {
    temp_pml4 = pml4;
  }

  if (auto it = app_loads->find(&file_entry); it != app_loads->end()) {
    AppLoadInfo app_load = it->second;
    auto err = CopyPageMaps(temp_pml4, app_load.pml4, 4, 256);
    app_load.pml4 = temp_pml4;
    return { app_load, err };
  }

  std::vector<uint8_t> file_buf(file_entry.file_size);
  fat::LoadFile(&file_buf[0], file_buf.size(), file_entry);

  auto elf_header = reinterpret_cast<Elf64_Ehdr*>(&file_buf[0]);
  if (memcmp(elf_header->e_ident, "\x7f" "ELF", 4) != 0) {
    return { {}, MAKE_ERROR(Error::kInvalidFile) };
  }

  auto [ last_addr, err_load ] = LoadELF(elf_header);
  if (err_load) {
    return { {}, err_load };
  }

  AppLoadInfo app_load{last_addr, elf_header->e_entry, temp_pml4};
  app_loads->insert(std::make_pair(&file_entry, app_load));

  if (auto [ pml4, err ] = SetupPML4(task); err) {
    return { app_load, err };
  } else {
    app_load.pml4 = pml4;
  }
  auto err = CopyPageMaps(app_load.pml4, temp_pml4, 4, 256);
  return { app_load, err };
}

const char* FsErrorText(const Error& err) {
  switch (err.Cause()) {
  case Error::kNotEmpty: return "directory not empty";
  case Error::kNoSuchEntry: return "no such file or directory";
  case Error::kAlreadyExists: return "already exists";
  case Error::kIsDirectory: return "is a directory (use rmdir)";
  case Error::kNotDirectory: return "not a directory";
  case Error::kInvalidFile: return "invalid name (use 8.3 names)";
  case Error::kNoEnoughMemory: return "no space left";
  default: return err.Name();
  }
}

fat::DirectoryEntry* FindCommand(const char* command, const char* cwd) {
  // 1) カレントディレクトリ基準のパスとして探す
  char abs_path[256];
  if (path::Resolve(cwd, command, abs_path, sizeof(abs_path))) {
    auto [ entry, post_slash ] = fat::FindFile(abs_path);
    if (entry != nullptr) {
      if (entry->attr == fat::Attribute::kDirectory || post_slash) {
        return nullptr;
      }
      return entry;
    }
  }
  if (strchr(command, '/') != nullptr) {
    return nullptr;
  }
  // 2) /apps/<command>
  char apps_path[256];
  if (strlen(command) + 7 > sizeof(apps_path)) {
    return nullptr;
  }
  strcpy(apps_path, "/apps/");
  strcat(apps_path, command);
  auto [ entry, post_slash ] = fat::FindFile(apps_path);
  if (entry == nullptr || entry->attr == fat::Attribute::kDirectory || post_slash) {
    return nullptr;
  }
  return entry;
}

// 空白区切りで最大 max 個の引数に分割する(s を書き換える)
int SplitArgs(char* s, char** argv, int max) {
  int n = 0;
  while (*s && n < max) {
    while (isspace(static_cast<unsigned char>(*s))) ++s;
    if (!*s) break;
    argv[n++] = s;
    while (*s && !isspace(static_cast<unsigned char>(*s))) ++s;
    if (*s) *s++ = '\0';
  }
  return n;
}

} // namespace

std::map<fat::DirectoryEntry*, AppLoadInfo>* app_loads;

Terminal::Terminal(Task& task, const TerminalDescriptor* term_desc)
    : task_{task} {
  if (term_desc) {
    show_window_ = term_desc->show_window;
    if (!term_desc->cwd.empty()) {
      task_.SetCwd(term_desc->cwd.c_str());
    }
    for (int i = 0; i < files_.size(); ++i) {
      if (term_desc->files[i]) {
        files_[i] = term_desc->files[i];
      } else {
        files_[i] = std::make_shared<TerminalFileDescriptor>(*this);
      }
    }
  } else {
    show_window_ = true;
    for (int i = 0; i < files_.size(); ++i) {
      files_[i] = std::make_shared<TerminalFileDescriptor>(*this);
    }
  }

  if (show_window_) {
    window_ = std::make_shared<ToplevelWindow>(
        kColumns * 8 + 8 + ToplevelWindow::kMarginX,
        kRows * 16 + 8 + ToplevelWindow::kMarginY,
        screen_config.pixel_format,
        "XinTerm");
    DrawTerminal(*window_->InnerWriter(), {0, 0}, window_->InnerSize());

    layer_id_ = layer_manager->NewLayer()
      .SetWindow(window_)
      .SetDraggable(true)
      .ID();

    PrintPrompt();
  }
  cmd_history_.resize(8);
}

Rectangle<int> Terminal::BlinkCursor() {
  cursor_visible_ = !cursor_visible_;
  DrawCursor(cursor_visible_);

  return {CalcCursorPos(), {7, 15}};
}

void Terminal::DrawCursor(bool visible) {
  if (show_window_) {
    const auto color = visible ? ToColor(0xffffff) : ToColor(0);
    FillRectangle(*window_->Writer(), CalcCursorPos(), {7, 15}, color);
  }
}

Vector2D<int> Terminal::CalcCursorPos() const {
  return ToplevelWindow::kTopLeftMargin +
      Vector2D<int>{4 + 8 * cursor_.x, 4 + 16 * cursor_.y};
}

Rectangle<int> Terminal::InputKey(
    uint8_t modifier, uint8_t keycode, char ascii) {
  DrawCursor(false);

  Rectangle<int> draw_area{CalcCursorPos(), {8*2, 16}};

  if (ascii == '\n') {
    linebuf_[linebuf_index_] = 0;
    if (linebuf_index_ > 0) {
      cmd_history_.pop_back();
      cmd_history_.push_front(linebuf_);
    }
    linebuf_index_ = 0;
    cmd_history_index_ = -1;

    cursor_.x = 0;
    if (cursor_.y < kRows - 1) {
      ++cursor_.y;
    } else {
      Scroll1();
    }
    ExecuteLine();
    PrintPrompt();
    draw_area.pos = ToplevelWindow::kTopLeftMargin;
    draw_area.size = window_->InnerSize();
  } else if (ascii == '\b') {
    if (cursor_.x > prompt_len_) {
      --cursor_.x;
      if (show_window_) {
        FillRectangle(*window_->Writer(), CalcCursorPos(), {8, 16}, {0, 0, 0});
      }
      draw_area.pos = CalcCursorPos();

      if (linebuf_index_ > 0) {
        --linebuf_index_;
      }
    }
  } else if (ascii != 0) {
    if (cursor_.x < kColumns - 1 && linebuf_index_ < kLineMax - 1) {
      linebuf_[linebuf_index_] = ascii;
      ++linebuf_index_;
      if (show_window_) {
        WriteAscii(*window_->Writer(), CalcCursorPos(), ascii, {255, 255, 255});
      }
      ++cursor_.x;
    }
  } else if (keycode == 0x51) { // down arrow
    draw_area = HistoryUpDown(-1);
  } else if (keycode == 0x52) { // up arrow
    draw_area = HistoryUpDown(1);
  }

  DrawCursor(true);

  return draw_area;
}

void Terminal::Scroll1() {
  Rectangle<int> move_src{
    ToplevelWindow::kTopLeftMargin + Vector2D<int>{4, 4 + 16},
    {8*kColumns, 16*(kRows - 1)}
  };
  window_->Move(ToplevelWindow::kTopLeftMargin + Vector2D<int>{4, 4}, move_src);
  FillRectangle(*window_->InnerWriter(),
                {4, 4 + 16*cursor_.y}, {8*kColumns, 16}, {0, 0, 0});
}

void Terminal::PrintPrompt() {
  const char* cwd = task_.Cwd();
  char buf[48];
  const size_t len = strlen(cwd);
  if (strcmp(cwd, "/") == 0) {
    strcpy(buf, ">");
  } else if (len > 24) {
    snprintf(buf, sizeof(buf), "...%s>", cwd + len - 20);
  } else {
    snprintf(buf, sizeof(buf), "%s>", cwd);
  }
  prompt_len_ = static_cast<int>(strlen(buf));
  Print(buf);
}

void Terminal::ExecuteLine() {
  ExecuteLineImpl();
  persist::Sync();  // コマンドで変更されたファイルを永続ディスクへ書き戻す
}

void Terminal::ExecuteLineImpl() {
  char* command = &linebuf_[0];
  char* first_arg = strchr(&linebuf_[0], ' ');
  char* redir_char = strchr(&linebuf_[0], '>');
  char* pipe_char = strchr(&linebuf_[0], '|');
  char* command_end = &linebuf_[strlen(&linebuf_[0])];

  auto trim_space = [&command](char* end_ptr) {
    while (command < end_ptr && isspace(end_ptr[-1])) {
      *--end_ptr = 0;
    }
  };
  trim_space(command_end);

  if (first_arg) {
    *first_arg = 0;
    do {
      ++first_arg;
    } while (isspace(*first_arg));
  }

  auto original_stdout = files_[1];
  int exit_code = 0;

  if (redir_char) {
    *redir_char = 0;
    trim_space(redir_char);
    char* redir_dest = &redir_char[1];
    while (isspace(*redir_dest)) {
      ++redir_dest;
    }

    char redir_abs[256];
    if (!path::Resolve(task_.Cwd(), redir_dest, redir_abs, sizeof(redir_abs))) {
      PrintToFD(*files_[2], "path too long\n");
      return;
    }
    auto [ file, post_slash ] = fat::FindFile(redir_abs);
    if (file == nullptr) {
      auto [ new_file, err ] = fat::CreateFile(redir_abs);
      if (err) {
        PrintToFD(*files_[2],
                  "failed to create a redirect file: %s\n", err.Name());
        return;
      }
      file = new_file;
    } else if (file->attr == fat::Attribute::kDirectory || post_slash) {
      PrintToFD(*files_[2], "cannot redirect to a directory\n");
      return;
    }
    files_[1] = std::make_shared<fat::FileDescriptor>(*file);
  }

  std::shared_ptr<PipeDescriptor> pipe_fd;
  uint64_t subtask_id = 0;

  if (pipe_char) {
    *pipe_char = 0;
    trim_space(pipe_char);
    char* subcommand = &pipe_char[1];
    while (isspace(*subcommand)) {
      ++subcommand;
    }

    auto& subtask = task_manager->NewTask();
    pipe_fd = std::make_shared<PipeDescriptor>(subtask);
    auto term_desc = new TerminalDescriptor{
      subcommand, true, false,
      { pipe_fd, files_[1], files_[2] },
      task_.Cwd()
    };
    files_[1] = pipe_fd;

    subtask_id = subtask
      .InitContext(TaskTerminal, reinterpret_cast<int64_t>(term_desc))
      .Wakeup()
      .ID();
    (*layer_task_map)[layer_id_] = subtask_id;
  }

  if (strcmp(command, "echo") == 0) {
    if (first_arg && first_arg[0] == '$') {
      if (strcmp(&first_arg[1], "?") == 0) {
        PrintToFD(*files_[1], "%d", last_exit_code_);
      }
    } else if (first_arg) {
      PrintToFD(*files_[1], "%s", first_arg);
    }
    PrintToFD(*files_[1], "\n");
  } else if (strcmp(command, "clear") == 0) {
    if (show_window_) {
      FillRectangle(*window_->InnerWriter(),
                    {4, 4}, {8*kColumns, 16*kRows}, {0, 0, 0});
    }
    cursor_.y = 0;
  } else if (strcmp(command, "lspci") == 0) {
    for (int i = 0; i < pci::num_device; ++i) {
      const auto& dev = pci::devices[i];
      auto vendor_id = pci::ReadVendorId(dev.bus, dev.device, dev.function);
      PrintToFD(*files_[1],
          "%02x:%02x.%d vend=%04x head=%02x class=%02x.%02x.%02x\n",
          dev.bus, dev.device, dev.function, vendor_id, dev.header_type,
          dev.class_code.base, dev.class_code.sub, dev.class_code.interface);
    }
  } else if (strcmp(command, "ls") == 0) {
    char* file_name = first_arg;
    bool verbose = false;
    if (file_name && file_name[0] == '-') {
      for (++file_name; *file_name && !isspace(*file_name); ++file_name) {
        if (*file_name == 'l') verbose = true;
      }
      while (isspace(*file_name)) file_name++;
    }
    char abs_ls[256];
    const char* ls_target = (file_name && file_name[0]) ? file_name : ".";
    if (!path::Resolve(task_.Cwd(), ls_target, abs_ls, sizeof(abs_ls))) {
      PrintToFD(*files_[2], "path too long\n");
      exit_code = 1;
    } else if (strcmp(abs_ls, "/") == 0) {
      ListAllEntries(*files_[1], fat::boot_volume_image->root_cluster, verbose);
    } else {
      auto [ dir, post_slash ] = fat::FindFile(abs_ls);
      if (dir == nullptr) {
        PrintToFD(*files_[2], "No such file or directory: %s\n", ls_target);
        exit_code = 1;
      } else if (dir->attr == fat::Attribute::kDirectory) {
        ListAllEntries(*files_[1], dir->FirstCluster(), verbose);
      } else {
        char name[13];
        fat::FormatName(*dir, name);
        if (post_slash) {
          PrintToFD(*files_[2], "%s is not a directory\n", name);
          exit_code = 1;
        } else {
          if (verbose) {
            PrintFileAttr(*files_[1], *dir);
          } else {
            if (files_[1]->IsTerminal() && dir->attr == fat::Attribute::kDirectory) {
              PrintToFD(*files_[1], "\033[94m%s\033[0m\n", name);
            } else {
              PrintToFD(*files_[1], "%s\n", name);
            }
          }
        }
      }
    }
  } else if (strcmp(command, "cat") == 0) {
    std::shared_ptr<FileDescriptor> fd;
    if (!first_arg || first_arg[0] == '\0') {
      fd = files_[0];
    } else {
      char abs_cat[256];
      if (!path::Resolve(task_.Cwd(), first_arg, abs_cat, sizeof(abs_cat))) {
        abs_cat[0] = '\0';
      }
      auto [ file_entry, post_slash ] = fat::FindFile(abs_cat);
      if (!file_entry) {
        PrintToFD(*files_[2], "no such file: %s\n", first_arg);
        exit_code = 1;
      } else if (file_entry->attr != fat::Attribute::kDirectory && post_slash) {
        char name[13];
        fat::FormatName(*file_entry, name);
        PrintToFD(*files_[2], "%s is not a directory\n", name);
        exit_code = 1;
      } else {
        fd = std::make_shared<fat::FileDescriptor>(*file_entry);
      }
    }
    if (fd) {
      char u8buf[1024];
      DrawCursor(false);
      while (true) {
        size_t read_size = ReadDelim(*fd, '\n', u8buf, sizeof(u8buf));
        if (read_size == 0) {
          break;
        }
        files_[1]->Write(u8buf, read_size);
      }
      DrawCursor(true);
    }
  } else if (strcmp(command, "noterm") == 0) {
    auto term_desc = new TerminalDescriptor{
      first_arg, true, false, files_, task_.Cwd()
    };
    task_manager->NewTask()
      .InitContext(TaskTerminal, reinterpret_cast<int64_t>(term_desc))
      .Wakeup();
  } else if (strcmp(command, "memstat") == 0) {
    const auto p_stat = memory_manager->Stat();
    PrintToFD(*files_[1], "Phys used : %lu frames (%llu MiB)\n",
        p_stat.allocated_frames,
        p_stat.allocated_frames * kBytesPerFrame / 1024 / 1024);
    PrintToFD(*files_[1], "Phys total: %lu frames (%llu MiB)\n",
        p_stat.total_frames,
        p_stat.total_frames * kBytesPerFrame / 1024 / 1024);
  } else if (strcmp(command, "ver") == 0 || strcmp(command, "uname") == 0) {
    PrintToFD(*files_[1], "XinOS 0.1 (based on MikanOS) x86_64\n");
  } else if (strcmp(command, "uptime") == 0) {
    const unsigned long sec = timer_manager->CurrentTick() / kTimerFreq;
    PrintToFD(*files_[1], "up %lu:%02lu:%02lu\n",
        sec / 3600, (sec / 60) % 60, sec % 60);
  } else if (strcmp(command, "help") == 0) {
    PrintToFD(*files_[1],
        "builtin: help ver uname uptime echo clear ls cat date memstat\n"
        "         cd pwd mkdir rmdir rm touch mv trash restore\n"
        "         emptytrash link unlink sync disk\n"
        "         lspci lsusb reboot poweroff noterm\n"
        "apps   : xasm xhl wc head tail grep sort more cp tedit paint ...\n");
  } else if (strcmp(command, "date") == 0) {
    EFI_TIME t;
    uefi_rt->GetTime(&t, nullptr);
    if (t.TimeZone == EFI_UNSPECIFIED_TIMEZONE) {
      PrintToFD(*files_[1], "%d-%02d-%02d %02d:%02d:%02d\n",
          t.Year, t.Month, t.Day, t.Hour, t.Minute, t.Second);
    } else {
      PrintToFD(*files_[1], "%d-%02d-%02d %02d:%02d:%02d ",
          t.Year, t.Month, t.Day, t.Hour, t.Minute, t.Second);
      if (t.TimeZone >= 0) {
        PrintToFD(*files_[1], "+%02d%02d\n", t.TimeZone / 60, t.TimeZone % 60);
      } else {
        PrintToFD(*files_[1], "-%02d%02d\n", -t.TimeZone / 60, -t.TimeZone % 60);
      }
    }
  } else if (strcmp(command, "pwd") == 0) {
    PrintToFD(*files_[1], "%s\n", task_.Cwd());
  } else if (strcmp(command, "cd") == 0) {
    char abs[256];
    const char* target = (first_arg && first_arg[0]) ? first_arg : "/";
    if (!path::Resolve(task_.Cwd(), target, abs, sizeof(abs))) {
      PrintToFD(*files_[2], "path too long\n");
      exit_code = 1;
    } else if (strcmp(abs, "/") == 0) {
      task_.SetCwd("/");
    } else {
      auto [ dir, post_slash ] = fat::FindFile(abs);
      if (dir == nullptr) {
        PrintToFD(*files_[2], "no such directory: %s\n", target);
        exit_code = 1;
      } else if (dir->attr != fat::Attribute::kDirectory) {
        PrintToFD(*files_[2], "not a directory: %s\n", target);
        exit_code = 1;
      } else {
        task_.SetCwd(abs);
      }
    }
  } else if (strcmp(command, "mkdir") == 0 || strcmp(command, "rmdir") == 0 ||
             strcmp(command, "rm") == 0 || strcmp(command, "touch") == 0) {
    char* argv[8];
    const int argc = first_arg ? SplitArgs(first_arg, argv, 8) : 0;
    if (argc == 0) {
      PrintToFD(*files_[2], "usage: %s <path>...\n", command);
      exit_code = 1;
    }
    for (int i = 0; i < argc; ++i) {
      char abs[256];
      if (!path::Resolve(task_.Cwd(), argv[i], abs, sizeof(abs))) {
        PrintToFD(*files_[2], "%s: path too long\n", argv[i]);
        exit_code = 1;
        continue;
      }
      if (strcmp(abs, "/") == 0) {
        PrintToFD(*files_[2], "%s: cannot operate on the root directory\n", command);
        exit_code = 1;
        continue;
      }
      Error err = MAKE_ERROR(Error::kSuccess);
      if (strcmp(command, "mkdir") == 0) {
        err = fat::CreateDirectory(abs).error;
      } else if (strcmp(command, "touch") == 0) {
        auto [ existing, post_slash ] = fat::FindFile(abs);
        if (existing == nullptr) {
          err = fat::CreateFile(abs).error;
        } else {
          fat::StampModified(*existing);  // 既存のファイルは更新日時だけ新しくする
        }
      } else {
        auto [ entry, post_slash ] = fat::FindFile(abs);
        const bool want_dir = strcmp(command, "rmdir") == 0;
        if (entry != nullptr && want_dir && entry->attr != fat::Attribute::kDirectory) {
          err = MAKE_ERROR(Error::kNotDirectory);
        } else if (entry != nullptr && !want_dir && entry->attr == fat::Attribute::kDirectory) {
          err = MAKE_ERROR(Error::kIsDirectory);
        } else {
          err = fat::RemoveEntry(abs);
        }
      }
      if (err) {
        PrintToFD(*files_[2], "%s: %s: %s\n", command, argv[i], FsErrorText(err));
        exit_code = 1;
      }
    }
  } else if (strcmp(command, "mv") == 0) {
    char* argv[3];
    const int argc = first_arg ? SplitArgs(first_arg, argv, 3) : 0;
    char src[256], dst[256];
    if (argc != 2) {
      PrintToFD(*files_[2], "usage: mv <src> <dst>\n");
      exit_code = 1;
    } else if (!path::Resolve(task_.Cwd(), argv[0], src, sizeof(src)) ||
               !path::Resolve(task_.Cwd(), argv[1], dst, sizeof(dst))) {
      PrintToFD(*files_[2], "path too long\n");
      exit_code = 1;
    } else if (strcmp(src, "/") == 0) {
      PrintToFD(*files_[2], "cannot move the root directory\n");
      exit_code = 1;
    } else {
      // dst が既存のディレクトリなら、その中へ同じ名前で移動する
      auto [ dst_entry, dst_slash ] = fat::FindFile(dst);
      const bool dst_is_dir = strcmp(dst, "/") == 0 ||
        (dst_entry != nullptr && dst_entry->attr == fat::Attribute::kDirectory);
      char final_dst[300];
      if (dst_is_dir) {
        const char* base = strrchr(src, '/') + 1;
        snprintf(final_dst, sizeof(final_dst), "%s%s%s", dst,
                 strcmp(dst, "/") == 0 ? "" : "/", base);
      } else {
        strcpy(final_dst, dst);
      }
      const size_t src_len = strlen(src);
      if (strncmp(final_dst, src, src_len) == 0 &&
          (final_dst[src_len] == '/' || final_dst[src_len] == '\0')) {
        PrintToFD(*files_[2], "cannot move a directory into itself\n");
        exit_code = 1;
      } else if (auto err = fat::MoveEntry(src, final_dst)) {
        PrintToFD(*files_[2], "mv: %s\n", FsErrorText(err));
        exit_code = 1;
      }
    }
  } else if (strcmp(command, "trash") == 0 || strcmp(command, "restore") == 0) {
    char* argv[8];
    const int argc = first_arg ? SplitArgs(first_arg, argv, 8) : 0;
    if (argc == 0) {
      PrintToFD(*files_[2], "usage: %s <%s>...\n", command,
                strcmp(command, "trash") == 0 ? "path" : "name in /trash");
      exit_code = 1;
    }
    for (int i = 0; i < argc; ++i) {
      Error err = MAKE_ERROR(Error::kSuccess);
      if (strcmp(command, "trash") == 0) {
        char abs[256];
        if (!path::Resolve(task_.Cwd(), argv[i], abs, sizeof(abs))) {
          PrintToFD(*files_[2], "%s: path too long\n", argv[i]);
          exit_code = 1;
          continue;
        }
        err = fsops::Trash(abs);
      } else {
        err = fsops::Restore(argv[i]);
      }
      if (err) {
        PrintToFD(*files_[2], "%s: %s: %s\n", command, argv[i], FsErrorText(err));
        exit_code = 1;
      }
    }
    desktop::RefreshTrash();
  } else if (strcmp(command, "link") == 0) {
    // link [-s] [-t] <表示名> <アイコン(.XIC のパス / なしは -)> <コマンド...>
    char buf[256];
    strncpy(buf, first_arg ? first_arg : "", sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    bool start_menu = false, with_terminal = false;
    char* p = buf;
    auto next_token = [&p]() -> char* {
      while (*p == ' ') ++p;
      if (!*p) return nullptr;
      char* tok = p;
      while (*p && *p != ' ') ++p;
      if (*p) *p++ = '\0';
      return tok;
    };
    char* label = next_token();
    while (label && label[0] == '-' && label[1] && !label[2]) {
      if (label[1] == 's') start_menu = true;
      else if (label[1] == 't') with_terminal = true;
      label = next_token();
    }
    char* icon = label ? next_token() : nullptr;
    while (*p == ' ') ++p;
    if (!label || !icon || !*p) {
      PrintToFD(*files_[2], "usage: link [-s: start menu] [-t: show terminal] <label> <icon.xic|-> <command...>\n");
      exit_code = 1;
    } else if (desktop::AddShortcut(label, p, strcmp(icon, "-") == 0 ? "" : icon,
                                    with_terminal, start_menu)) {
      PrintToFD(*files_[2], "link: failed\n");
      exit_code = 1;
    }
  } else if (strcmp(command, "unlink") == 0) {
    bool start_menu = false;
    const char* label = first_arg;
    if (label && strncmp(label, "-s ", 3) == 0) {
      start_menu = true;
      label += 3;
      while (*label == ' ') ++label;
    }
    if (!label || !*label) {
      PrintToFD(*files_[2], "usage: unlink [-s] <label>\n");
      exit_code = 1;
    } else if (desktop::RemoveShortcut(label, start_menu)) {
      PrintToFD(*files_[2], "unlink: no such shortcut: %s\n", label);
      exit_code = 1;
    }
  } else if (strcmp(command, "emptytrash") == 0) {
    if (auto err = fsops::EmptyTrash()) {
      PrintToFD(*files_[2], "emptytrash: %s\n", FsErrorText(err));
      exit_code = 1;
    }
    desktop::RefreshTrash();
  } else if (strcmp(command, "sync") == 0) {
    if (!persist::IsMounted()) {
      PrintToFD(*files_[2], "no persistent disk\n");
    } else {
      const long n = persist::Sync();
      if (n < 0) {
        PrintToFD(*files_[2], "sync failed\n");
      } else {
        PrintToFD(*files_[1], "synced %ld bytes\n", n);
      }
    }
  } else if (strcmp(command, "disk") == 0) {
    if (persist::IsMounted()) {
      PrintToFD(*files_[1], "persistent disk: %lu MiB on %s\n",
                persist::VolumeBytes() >> 20, persist::Description());
    } else {
      PrintToFD(*files_[1], "no persistent disk (RAM volume, changes are lost)\n");
    }
  } else if (strcmp(command, "reboot") == 0) {
    persist::Sync();
    uefi_rt->ResetSystem(EfiResetWarm, EFI_SUCCESS, 0, nullptr);
  } else if (strcmp(command, "poweroff") == 0) {
    persist::Sync();
    uefi_rt->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, nullptr);
  } else if (strcmp(command, "lsusb") == 0) {
    auto devmgr = usb::xhci::controller->DeviceManager();
    for (int slot = 1; slot < 256; ++slot) {
      auto dev = devmgr->FindBySlot(slot);
      if (!dev) {
        continue;
      }
      PrintToFD(*files_[1], "Slot %d: ID %04x:%04x Class %d.%d.%d\n",
                slot,
                dev->DeviceDesc().vendor_id,
                dev->DeviceDesc().product_id,
                dev->DeviceDesc().device_class,
                dev->DeviceDesc().device_sub_class,
                dev->DeviceDesc().device_protocol);
    }
  } else if (strcmp(command, "usbtest") == 0) {
    [&]{
      if (!usb::cdc::driver) {
        PrintToFD(*files_[2], "CDC device not exist\n");
        exit_code = 1;
        return;
      }

      size_t send_len;
      if (first_arg && first_arg[0]) {
        send_len = strlen(first_arg);
        usb::cdc::driver->SendSerial(first_arg, send_len);
      } else {
        send_len = 1;
        usb::cdc::driver->SendSerial("a", 1);
      }

      std::vector<uint8_t> buf(send_len);
      int recv_len = usb::cdc::driver->ReceiveSerial(buf.data(), send_len);
      while (recv_len == 0) {
        recv_len = usb::cdc::driver->ReceiveSerial(buf.data(), send_len);
      }
      files_[1]->Write(buf.data(), recv_len);
      PrintToFD(*files_[1], "\n");
    }();
  } else if (strcmp(command, "setbaud") == 0) {
    [&]{
      usb::cdc::LineCoding line_coding{
        9600,
        usb::cdc::CharFormat::kStopBit1,
        usb::cdc::ParityType::kNone,
        8
      };

      if (first_arg && first_arg[0]) {
        char *endp;
        line_coding.dte_rate = strtol(first_arg, &endp, 0);
        if (*endp != '\0') {
          PrintToFD(*files_[2], "Baud rate must be an integer");
          exit_code = 1;
          return;
        }
      }

      if (!usb::cdc::driver) {
        PrintToFD(*files_[2], "CDC device not exist\n");
        exit_code = 1;
        return;
      }

      PrintToFD(*files_[2], "Setting baud rate to %u\n", line_coding.dte_rate);
      usb::cdc::driver->SetLineCoding(line_coding);
    }();
  } else if (strcmp(command, "comproc") == 0) {
    [&]{
      if (!usb::cdc::driver) {
        PrintToFD(*files_[2], "CDC device not exist\n");
        exit_code = 1;
        return;
      }

      std::vector<uint8_t> insn;

      if (first_arg && strcmp(first_arg, "sample") == 0) {
        const std::array<uint8_t, 14 * 2> kSample = {
          0x00, 0x20,
          0xC1, 0x00,
          0xA3, 0x03,
          0x94, 0x02,
          0xA0, 0x00,
          0xC2, 0x21,
          0xC0, 0x20,
          0x00, 0x20,
          0xB0, 0x02,
          0xC1, 0x00,
          0x00, 0x21,
          0xC3, 0x20,
          0xA4, 0x00,
          0xFF, 0xFF,
        };
        insn.resize(kSample.size());
        std::copy(kSample.begin(), kSample.end(), insn.begin());
      } else {
        uint8_t buf[2];
        while (files_[0]->Read(buf, 2) == 2) {
          insn.push_back(buf[0]);
          insn.push_back(buf[1]);
        }
        insn.push_back(0xff);
        insn.push_back(0xff);
      }

      PrintToFD(*files_[1], "Sending instructions to ComProc CPU\n");
      usb::cdc::driver->SendSerial(&insn[0], insn.size());

      PrintToFD(*files_[1], "Receiving exit code from ComProc CPU\n");
      uint8_t code = 0;
      int recv_len = usb::cdc::driver->ReceiveSerial(&code, 1);
      while (recv_len == 0) {
        recv_len = usb::cdc::driver->ReceiveSerial(&code, 1);
      }
      PrintToFD(*files_[1], "exit_code=%d\n", code);
    }();
  } else if (command[0] != 0) {
    auto file_entry = FindCommand(command, task_.Cwd());
    if (!file_entry) {
      PrintToFD(*files_[2], "no such command: %s\n", command);
      exit_code = 1;
    } else {
      auto [ ec, err ] = ExecuteFile(*file_entry, command, first_arg);
      if (err) {
        PrintToFD(*files_[2], "failed to exec file: %s\n", err.Name());
        exit_code = -ec;
      } else {
        exit_code = ec;
      }
    }
  }

  if (pipe_fd) {
    pipe_fd->FinishWrite();
    __asm__("cli");
    auto [ ec, err ] = task_manager->WaitFinish(subtask_id);
    (*layer_task_map)[layer_id_] = task_.ID();
    __asm__("sti");
    if (err) {
      Log(kWarn, "failed to wait finish: %s\n", err.Name());
    }
    exit_code = ec;
  }

  last_exit_code_ = exit_code;
  files_[1] = original_stdout;
}

WithError<int> Terminal::ExecuteFile(fat::DirectoryEntry& file_entry,
                                     char* command, char* first_arg) {
  __asm__("cli");
  auto& task = task_manager->CurrentTask();
  __asm__("sti");

  auto [ app_load, err ] = LoadApp(file_entry, task);
  if (err) {
    return { 0, err };
  }

  LinearAddress4Level args_frame_addr{0xffff'ffff'ffff'f000};
  if (auto err = SetupPageMaps(args_frame_addr, 1)) {
    return { 0, err };
  }
  auto argv = reinterpret_cast<char**>(args_frame_addr.value);
  int argv_len = 32; // argv = 8x32 = 256 bytes
  auto argbuf = reinterpret_cast<char*>(args_frame_addr.value + sizeof(char*) * argv_len);
  int argbuf_len = 4096 - sizeof(char*) * argv_len;
  auto argc = MakeArgVector(command, first_arg, argv, argv_len, argbuf, argbuf_len);
  if (argc.error) {
    return { 0, argc.error };
  }

  // #@@range_begin(increase_appstack)
  const int stack_size = 16 * 4096;
  LinearAddress4Level stack_frame_addr{0xffff'ffff'ffff'f000 - stack_size};
  // #@@range_end(increase_appstack)
  if (auto err = SetupPageMaps(stack_frame_addr, stack_size / 4096)) {
    return { 0, err };
  }

  for (int i = 0; i < files_.size(); ++i) {
    task.Files().push_back(files_[i]);
  }

  const uint64_t elf_next_page =
    (app_load.vaddr_end + 4095) & 0xffff'ffff'ffff'f000;
  task.SetDPagingBegin(elf_next_page);
  task.SetDPagingEnd(elf_next_page);

  task.SetFileMapEnd(stack_frame_addr.value);

  int ret = CallApp(argc.value, argv, 3 << 3 | 3, app_load.entry,
                    stack_frame_addr.value + stack_size - 8,
                    &task.OSStackPointer());

  task.Files().clear();
  task.FileMaps().clear();

  if (auto err = CleanPageMaps(LinearAddress4Level{0xffff'8000'0000'0000})) {
    return { ret, err };
  }
  return { ret, FreePML4(task) };
}

const std::array<PixelColor, 8> kAnsiColorCodes = {{
  {  0,   0,   0}, // black
  {170,   0,   0}, // red
  {  0, 170,   0}, // green
  {170,  85,   0}, // yellow
  {  0,   0, 170}, // blue
  {170,   0, 170}, // magenta
  {  0, 170, 170}, // cyan
  {170, 170, 170}, // white
}};
const std::array<PixelColor, 8> kAnsiColorCodesBright = {{
  { 85,  85,  85}, // black
  {255,  85,  85}, // red
  { 85, 255,  85}, // green
  {255, 255,  85}, // yellow
  { 85,  85, 255}, // blue
  {255,  85, 255}, // magenta
  { 85, 255, 255}, // cyan
  {255, 255, 255}, // white
}};

void Terminal::Print(char32_t c) {
  switch (esc_seq_state_) {
  case EscSeqState::kInit:
    if (c == U'\033') { // ANSI エスケープシーケンス
      esc_seq_state_ = EscSeqState::kEsc;
      return;
    }
    break;
  case EscSeqState::kEsc:
    if (c == U'[') {
      esc_seq_state_ = EscSeqState::kCSI;
      return;
    }
    break;
  case EscSeqState::kCSI:
    if (U'0' <= c && c <= U'9') {
      esc_seq_state_ = EscSeqState::kNum;
      esc_seq_n_ = c - U'0';
      return;
    }
    break;
  case EscSeqState::kNum:
    if (c == U'm') {
      esc_seq_state_ = EscSeqState::kInit;
      if (esc_seq_n_ == 0) {
        text_color_ = PixelColor{255, 255, 255};
      } else if (30 <= esc_seq_n_ && esc_seq_n_ <= 37) {
        text_color_ = kAnsiColorCodes[esc_seq_n_ - 30];
      } else if (90 <= esc_seq_n_ && esc_seq_n_ <= 97) {
        text_color_ = kAnsiColorCodesBright[esc_seq_n_ - 90];
      }
      return;
    } else if (U'0' <= c && c <= U'9') {
      esc_seq_n_ = esc_seq_n_ * 10 + (c - U'0');
      return;
    }
    break;
  }

  esc_seq_state_ = EscSeqState::kInit;

  if (!show_window_) {
    return;
  }

  auto newline = [this]() {
    cursor_.x = 0;
    if (cursor_.y < kRows - 1) {
      ++cursor_.y;
    } else {
      Scroll1();
    }
  };

  if (c == U'\n') {
    newline();
  } else if (IsHankaku(c)) {
    if (cursor_.x == kColumns) {
      newline();
    }
    WriteUnicode(*window_->Writer(), CalcCursorPos(), c, text_color_);
    ++cursor_.x;
  } else {
    if (cursor_.x >= kColumns - 1) {
      newline();
    }
    WriteUnicode(*window_->Writer(), CalcCursorPos(), c, text_color_);
    cursor_.x += 2;
  }
}

void Terminal::Print(const char* s, std::optional<size_t> len) {
  const auto cursor_before = CalcCursorPos();
  DrawCursor(false);

  size_t i = 0;
  const size_t len_ = len ? *len : std::numeric_limits<size_t>::max();

  while (s[i] && i < len_) {
    const auto [ u32, bytes ] = ConvertUTF8To32(&s[i]);
    if (bytes > 0) {
      Print(u32);
      i += bytes;
    } else { // UTF-8 文字ではない
      Print('?');
      i++;
    }
  }

  DrawCursor(true);
  const auto cursor_after = CalcCursorPos();

  Vector2D<int> draw_pos{ToplevelWindow::kTopLeftMargin.x, cursor_before.y};
  Vector2D<int> draw_size{window_->InnerSize().x,
                          cursor_after.y - cursor_before.y + 16};

  Rectangle<int> draw_area{draw_pos, draw_size};

  Message msg = MakeLayerMessage(
      task_.ID(), LayerID(), LayerOperation::DrawArea, draw_area);
  __asm__("cli");
  task_manager->SendMessage(1, msg);
  __asm__("sti");
}

void Terminal::Redraw() {
  Rectangle<int> draw_area{ToplevelWindow::kTopLeftMargin,
                           window_->InnerSize()};

  Message msg = MakeLayerMessage(
      task_.ID(), LayerID(), LayerOperation::DrawArea, draw_area);
  __asm__("cli");
  task_manager->SendMessage(1, msg);
  __asm__("sti");
}

Rectangle<int> Terminal::HistoryUpDown(int direction) {
  if (direction == -1 && cmd_history_index_ >= 0) {
    --cmd_history_index_;
  } else if (direction == 1 && cmd_history_index_ + 1 < cmd_history_.size()) {
    ++cmd_history_index_;
  }

  cursor_.x = prompt_len_;
  const auto first_pos = CalcCursorPos();

  Rectangle<int> draw_area{first_pos, {8*(kColumns - 1), 16}};
  FillRectangle(*window_->Writer(), draw_area.pos, draw_area.size, {0, 0, 0});

  const char* history = "";
  if (cmd_history_index_ >= 0) {
    history = &cmd_history_[cmd_history_index_][0];
  }

  strcpy(&linebuf_[0], history);
  linebuf_index_ = strlen(history);

  WriteString(*window_->Writer(), first_pos, history, {255, 255, 255});
  cursor_.x = linebuf_index_ + prompt_len_;
  return draw_area;
}

void TaskTerminal(uint64_t task_id, int64_t data) {
  const auto term_desc = reinterpret_cast<TerminalDescriptor*>(data);
  bool show_window = true;
  if (term_desc) {
    show_window = term_desc->show_window;
  }

  __asm__("cli");
  Task& task = task_manager->CurrentTask();
  Terminal* terminal = new Terminal{task, term_desc};
  if (show_window) {
    layer_manager->Move(terminal->LayerID(), {100, 200});
    layer_task_map->insert(std::make_pair(terminal->LayerID(), task_id));
    active_layer->Activate(terminal->LayerID());
  }
  __asm__("sti");

  if (term_desc && !term_desc->command_line.empty()) {
    for (int i = 0; i < term_desc->command_line.length(); ++i) {
      terminal->InputKey(0, 0, term_desc->command_line[i]);
    }
    terminal->InputKey(0, 0, '\n');
  }

  if (term_desc && term_desc->exit_after_command) {
    delete term_desc;
    __asm__("cli");
    task_manager->Finish(terminal->LastExitCode());
  }

  auto add_blink_timer = [task_id](unsigned long t){
    timer_manager->AddTimer(Timer{t + static_cast<int>(kTimerFreq * 0.5),
                                  1, task_id});
  };
  add_blink_timer(timer_manager->CurrentTick());

  bool window_isactive = false;

  while (true) {
    __asm__("cli");
    auto msg = task.ReceiveMessage();
    if (!msg) {
      task.Sleep();
      __asm__("sti");
      continue;
    }
    __asm__("sti");

    switch (msg->type) {
    case Message::kTimerTimeout:
      add_blink_timer(msg->arg.timer.timeout);
      if (show_window && window_isactive) {
        const auto area = terminal->BlinkCursor();
        Message msg = MakeLayerMessage(
            task_id, terminal->LayerID(), LayerOperation::DrawArea, area);
        __asm__("cli");
        task_manager->SendMessage(1, msg);
        __asm__("sti");
      }
      break;
    case Message::kKeyPush:
      if (msg->arg.keyboard.press) {
        const auto area = terminal->InputKey(msg->arg.keyboard.modifier,
                                             msg->arg.keyboard.keycode,
                                             msg->arg.keyboard.ascii);
        if (show_window) {
          Message msg = MakeLayerMessage(
              task_id, terminal->LayerID(), LayerOperation::DrawArea, area);
          __asm__("cli");
          task_manager->SendMessage(1, msg);
          __asm__("sti");
        }
      }
      break;
    case Message::kWindowActive:
      window_isactive = msg->arg.window_active.activate;
      break;
    case Message::kWindowClose:
      CloseLayer(msg->arg.window_close.layer_id);
      __asm__("cli");
      task_manager->Finish(terminal->LastExitCode());
      break;
    default:
      break;
    }
  }
}

TerminalFileDescriptor::TerminalFileDescriptor(Terminal& term)
    : term_{term} {
}

size_t TerminalFileDescriptor::Read(void* buf, size_t len) {
  char* bufc = reinterpret_cast<char*>(buf);

  while (true) {
    __asm__("cli");
    auto msg = term_.UnderlyingTask().ReceiveMessage();
    if (!msg) {
      term_.UnderlyingTask().Sleep();
      continue;
    }
    __asm__("sti");

    if (msg->type != Message::kKeyPush || !msg->arg.keyboard.press) {
      continue;
    }
    if (msg->arg.keyboard.modifier & (kLControlBitMask | kRControlBitMask)) {
      char s[3] = "^ ";
      s[1] = toupper(msg->arg.keyboard.ascii);
      term_.Print(s);
      if (msg->arg.keyboard.keycode == 7 /* D */) {
        return 0; // EOT
      }
      continue;
    }

    bufc[0] = msg->arg.keyboard.ascii;
    term_.Print(bufc, 1);
    term_.Redraw();
    return 1;
  }
}

size_t TerminalFileDescriptor::Write(const void* buf, size_t len) {
  term_.Print(reinterpret_cast<const char*>(buf), len);
  term_.Redraw();
  return len;
}

size_t TerminalFileDescriptor::Load(void* buf, size_t len, size_t offset) {
  return 0;
}

PipeDescriptor::PipeDescriptor(Task& task) : task_{task} {
}

size_t PipeDescriptor::Read(void* buf, size_t len) {
  if (len_ > 0) {
    const size_t copy_bytes = std::min(len_, len);
    memcpy(buf, data_, copy_bytes);
    len_ -= copy_bytes;
    memmove(data_, &data_[copy_bytes], len_);
    return copy_bytes;
  }

  if (closed_) {
    return 0;
  }

  while (true) {
    __asm__("cli");
    auto msg = task_.ReceiveMessage();
    if (!msg) {
      task_.Sleep();
      continue;
    }
    __asm__("sti");

    if (msg->type != Message::kPipe) {
      continue;
    }

    if (msg->arg.pipe.len == 0) {
      closed_ = true;
      return 0;
    }

    const size_t copy_bytes = std::min<size_t>(msg->arg.pipe.len, len);
    memcpy(buf, msg->arg.pipe.data, copy_bytes);
    len_ = msg->arg.pipe.len - copy_bytes;
    memcpy(data_, &msg->arg.pipe.data[copy_bytes], len_);
    return copy_bytes;
  }
}

size_t PipeDescriptor::Write(const void* buf, size_t len) {
  auto bufc = reinterpret_cast<const char*>(buf);
  Message msg{Message::kPipe};
  size_t sent_bytes = 0;
  while (sent_bytes < len) {
    msg.arg.pipe.len = std::min(len - sent_bytes, sizeof(msg.arg.pipe.data));
    memcpy(msg.arg.pipe.data, &bufc[sent_bytes], msg.arg.pipe.len);
    sent_bytes += msg.arg.pipe.len;
    __asm__("cli");
    task_.SendMessage(msg);
    __asm__("sti");
  }
  return len;
}

void PipeDescriptor::FinishWrite() {
  Message msg{Message::kPipe};
  msg.arg.pipe.len = 0;
  __asm__("cli");
  task_.SendMessage(msg);
  __asm__("sti");
}

/** @brief デスクトップ(スタートメニュー等)からコマンドを実行する端末タスクを起動する．
 *
 * show_window が false なら端末ウィンドウは出さず、コマンド終了でタスクも終了する．
 */
void LaunchTerminalCommand(const char* command, bool show_window, const char* cwd) {
  auto desc = new TerminalDescriptor{command, !show_window, show_window, {},
                                     cwd ? cwd : ""};
  task_manager->NewTask()
    .InitContext(TaskTerminal, reinterpret_cast<int64_t>(desc))
    .Wakeup();
}

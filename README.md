# CXDebugger

Debug native and emulated programs. Step through code, set breakpoints and
inspect registers and memory.

| Command | Interface |
| --- | --- |
| `CXDebugger` | Interactive console |
| `CXDebuggerGUI` | Desktop window |
| `CXDebuggerTUI` | Terminal window |

## Build

Use a C compiler and CMake 3.21 or newer. The Linux desktop build needs
GTK 3 development headers. For a build without the desktop window, pass
`-DCXDEBUGGER_BUILD_GUI=OFF` when configuring.

```sh
git submodule update --init --recursive
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

## Interface language

In the Linux desktop app, open **Options → Preferences → General → Language**
and select English, Русский, Deutsch or Español. Choose **Apply** to switch
languages immediately. The executable includes the translations from `po/`.
To add a language, create its UTF-8 PO file and register its code and native
name with `cx_embed_language` in `CMakeLists.txt`.

## Run

```sh
CXDebugger --native -- ./program
CXDebugger --emul -- ./program
CXDebugger --check-script script.ds
```

Run `CXDebugger --help` for command-line options, or type `help` at the
debugger prompt.

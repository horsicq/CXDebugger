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

## Run

```sh
CXDebugger --native -- ./program
CXDebugger --emul -- ./program
CXDebugger --check-script script.ds
```

Run `CXDebugger --help` for command-line options, or type `help` at the
debugger prompt.

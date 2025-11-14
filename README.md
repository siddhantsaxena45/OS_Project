Axon Shell — small educational C shell
=====================================

Overview
--------

Axon Shell is a small, educational command-line shell implemented in C. This repository contains a single source file, `axon_shell.c`, which implements a minimal shell for learning purposes (parsing input, launching simple commands, basic job control may be included depending on the implementation).

Goals
-----

- Provide a compact example of a C-based shell program.
- Serve as a learning reference for process creation and simple command parsing in C.

Files
-----

- `axon_shell.c` — main source file for the small shell.

Building
--------

Use a C compiler such as `gcc`. On Windows you can use MinGW or WSL; on Linux/macOS just use the system `gcc`.

PowerShell / Windows (MinGW):

```
gcc axon_shell.c -o axon_shell.exe
./axon_shell.exe
```

Linux / macOS:

```
gcc axon_shell.c -o axon_shell
./axon_shell
```

Usage
-----

After building, run the produced executable. The shell will typically prompt for commands; type common shell commands like `ls`, `echo`, `cat`, or enter full paths to executables. This project is intended for demonstration and education, so some advanced shell features may be missing.

Contributing
------------

If you want to extend or improve this project:

- Add small, focused commits.
- Open an issue describing the feature or bug.
- Submit a pull request with tests or usage notes if applicable.

# Historical material

This folder keeps the material that the 2014 project started from. It is kept for
attribution and context, not as current documentation.

| File | What it is |
|---|---|
| [TaskDirections.pdf](TaskDirections.pdf) | The C++ internship test task issued by Kodisoft in 2014 (Ukrainian/English). It asks for a C++11 class that launches and monitors a Win32 process, restarts it after a crash or exit, exposes handle, ID and status, supports stop and start, logs events, offers `std::function<void()>` callbacks, is thread-safe and releases all resources. The "advanced" part asks for attaching to a running process by PID and restarting it with the same arguments. |
| [original-readme.md](original-readme.md) | The README of the original repository, unchanged. |

The original sources (`Process.h/.cpp`, `Logger.h/.cpp`, `Exceptions.h`, `driver.cpp`),
the Visual Studio 2013 solution and the generated Doxygen output were removed from the
working tree during the 2026 modernization. They are still available in Git history;
commit `b8a0a38` is the last one with that layout:

```bash
git show b8a0a38:Process.cpp
git checkout b8a0a38 -- Process.cpp   # restores the file into the working tree
```

[docs/migration.md](../migration.md) maps the old API and behaviour to the current one.

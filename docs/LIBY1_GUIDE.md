# `liby1` → InniLib Migration Notice

> **`liby1` has been superseded by [InniLib 2.0](INNILIB_GUIDE.md).**

InniLib provides a unified, pure-C Hardware Abstraction Layer for **Innioasis Y1**, **Innioasis Y2**, and **future models** behind `innilib/include/innilib.h` (`inni_*` API, `libinni.a` / `libinni.so`).

- Existing projects that still `#include "liby1.h"` or link against `liby1.a` / `liby1.so` continue to build cleanly via the compatibility shim (`innilib/include/liby1.h` and `liby1/Makefile`).
- For all new development and API documentation, see **[InniLib Developer Guide](INNILIB_GUIDE.md)**.

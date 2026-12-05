# vendored minimodem FSK core

`fsk.c` and `fsk.h` are copied **verbatim** from minimodem 0.24:

- upstream: <https://github.com/kamalmostafa/minimodem> (`src/fsk.c`, `src/fsk.h`)
- local checkout used: `../minimodem/src/` (sibling of the squawk tree)
- copyright: (C) 2011-2020 Kamal Mostafa <kamal@whence.com>

License: **GNU GPL v3 or later** (the original copyright/license headers are
kept unmodified in both files). Linking this code into squawk makes the
resulting binary GPL-3, which matches squawk's own `GPL-3.0-or-later` license.

`fsk.c` needs FFTW3f (`fftw3f.h`, `-lfftw3f`).

## How squawk uses it

`squawk/src/phy/phy.c` `#include`s `fsk.c` directly:

```c
#include "fsk.c"
```

Reason: squawk's (Lead-owned, fixed) `Makefile` compiles only
`src/phy/phy.c`/`src/phy/tones.c` and does **not** list any vendored object, so
the FSK implementation has to end up in the PHY translation unit. The include
path `-Ivendor/minimodem` comes from the Makefile's `CPPFLAGS` (and the explicit
test build command). If a separate `vendor/minimodem/fsk.o` is ever added to
`SRC`, remove that include to avoid duplicate symbols.

No changes were made to the vendored sources.

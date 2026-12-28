# Third-party notices

This repository's own files are MIT licensed (see LICENSE). The following
third-party components are used by the task environment or tooling but are
not owned by the task authors.

| Component | Use | License / notice |
| --- | --- | --- |
| Debian bookworm base image | Runtime environment | Debian free software; per-package copyright files in the image (https://www.debian.org/legal/licenses/) |
| GCC 12 / libstdc++ | Compiler and C++ runtime | GPL-3.0-or-later with the GCC Runtime Library Exception 3.1; exception text in licenses/GCC-Runtime-Library-Exception-3.1.txt, GPL text in licenses/GPL-3.0.txt |
| CMake, Ninja | Build tools only | BSD-style licenses of their projects |
| clang-format | Style checker only | Apache-2.0 with LLVM Exception |
| git | Version control in the image | GPL-2.0 |
| python3 | Verifier scripting only | PSF License |

The GCC Runtime Library Exception permits compiling and distributing
non-GPL programs with the GCC toolchain, so the MIT-licensed task code can be
built in the environment without changing its license. Copies of the two GCC
license texts are included under licenses/ for traceability. Tooling packages
are installed at image build time and are not redistributed as source in this
repository.

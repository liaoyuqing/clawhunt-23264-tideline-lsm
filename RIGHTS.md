# Sources, authorship and rights

## Authorship

The task statement, the starting Tideline implementation, the reference
implementation, the benchmark, the hidden tests, the rubric checker, the
documentation and the packaging scripts in this repository were written for
this delivery in 2026. They are original work of the Tideline Task Authors and
are released under the MIT License in LICENSE.

## Rights granted

The rights holder grants a worldwide, non-exclusive, royalty-free,
irrevocable license to use, reproduce, modify, adapt, translate, merge,
publish, distribute, sublicense and otherwise exploit the task materials,
including use of the texts, source code, benchmark inputs and outputs for AI
model training, fine-tuning, evaluation, benchmarking and derivative works,
and to redistribute derivatives. Attribution is requested but not required.
This grant covers all files in this repository except the third-party license
texts under licenses/, which remain under their own terms.

## Data and compliance

- All keys, values, workloads, seeds and expected outputs are generated
  deterministically by the code in this repository. No production data,
  customer records, personal data, credentials, API keys or private
  identifiers are included.
- No third-party source code or benchmark data is embedded in the task
  package. The starting and reference engines use only the C++ standard
  library and POSIX system calls.
- The runtime image is built from the public Debian bookworm base image and
  installs g++, CMake, Ninja, clang-format, git and python3 from Debian. Their
  licenses are listed in THIRD_PARTY_NOTICES.md; the GNU GPL text and the GCC
  Runtime Library Exception are reproduced under licenses/.
- The task does not depend on any external service, account, credential or
  network access at run time. The environment is configured with network
  access disabled.

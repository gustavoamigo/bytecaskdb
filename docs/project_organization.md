# ByteCaskDB — Project Organization

## License Boundaries

ByteCaskDB is **dual-licensed** by design: the storage engine is MIT, and the
MariaDB integration is GPL-2.0. The boundary is strict and physical — it maps
directly to directory boundaries in the repository.

Every source file carries an SPDX identifier on its first line:

```
// SPDX-License-Identifier: MIT          ← engine, tests, benchmarks, C bridge
// SPDX-License-Identifier: GPL-2.0-only ← bytecaskdb-mariadb-plugin/ only
```

This is machine-readable by GitHub's license detector, `licensee`, the REUSE
tool, and most IDE license-compliance scanners. `GPL-2.0-only` is used (not the
ambiguous `GPL-2.0`) because MariaDB's plugin API does not grant "or later"
permissions.

### MIT — Core Engine (`bytecaskdb/`, `include/`)

Everything needed to build or embed ByteCaskDB as a library is MIT:

| Path | What it is |
|------|------------|
| `bytecaskdb/*.cppm` | C++23 module sources — the engine |
| `bytecaskdb/bytecask.cpp` | Engine entry point |
| `include/bytecask.hpp` | Public C++ header for out-of-tree consumers (no module imports) |
| `bytecaskdb/bytecask_hpp.cpp` | Its implementation, bridging to the modules (no MariaDB headers; MIT-clean) |

These files contain **no MariaDB headers** and impose no GPL obligations on
callers. A third party can embed them, link them, or ship them under their
own MIT-compatible terms.

### MIT — SQL Layer (`bytecaskdb-sql-layer/`)

A SQL layer on the engine's public API (#487), MIT like the core. It links
`libbytecask.a` through `include/bytecask.hpp`, as the plugin does, and
includes no MariaDB header: the plugin may depend on it, never the reverse,
and CI builds it with no MariaDB development package installed. Today it
holds the end-to-end prototype of #497; files marked `// prototype:` are
disposable and will be replaced by the designed layers.

Its C++ is organized as C++23 modules, as the engine's is: one interface unit
per module, named `bytecask.sql.<name>`, holding its declarations and
definitions. A module is split into implementation units only when it is
large, as the engine splits `bytecask.cppm`; none of the layer's is today.
`algebra/plan_api.cpp`, the C API's definitions behind `bc_plan.h`, is a plain
translation unit.

| Module | File | What it is |
|--------|------|------------|
| `bytecask.sql.key_codec` | `codec/key_codec.cppm` | Mem-comparable key encoding |
| `bytecask.sql.row_codec` | `codec/row_codec.cppm` | Row format |
| `bytecask.sql.catalog` | `catalog/catalog.cppm` | Tables, permanent column ids, indexes, persisted under namespace `0x01` |
| `bytecask.sql.runtime` | `algebra/runtime.cppm` | The C++ side of the plan API: the types `bc_plan.h` leaves opaque, and the symbol table a run-time loader links plans against |
| `bytecask.sql.ast` | `sql/ast.cppm` | The AST the parser hands the binder |
| `bytecask.sql.parser` | `sql/parser.cppm` | libpg_query behind `parse()`; no importer sees its headers |
| `bytecask.sql.text` | `sql/text.cppm` | Each type's text, as PostgreSQL's input and output functions read and write it: a wire parameter's and a string literal's |
| `bytecask.sql.binder` | `sql/binder.cppm` | Names to ids, parameter types from use, literals folded to the types they meet |
| `bytecask.sql.codegen` | `plan/codegen.cppm` | Planner and code generator |
| `bytecask.sql.tcc_loader` | `plan/tcc_loader.cppm` | TinyCC in process; no importer sees `libtcc.h` |
| `bytecask.sql.api` | `api/database.cppm` | The embedded API |

One header: `algebra/bc_plan.h`, the C contract, which generated plans,
TinyCC and clang-as-C read. Its `extern "C"` definitions are
`algebra/plan_api.cpp`, a plain translation unit that includes the header and
imports the modules, standard headers first, for the reason
`bytecaskdb/bytecask_hpp.cpp` gives. The hand-written plans in `plans/*.c`
are C. The tests import the modules; the fixtures they share are modules too
(`bytecask.sql.tests.*`, under `tests/`). Two more headers of the same kind
are planned, each at a boundary another toolchain consumes: the C ABI for the
bindings (#494) and a header bridge for the plugin, the counterpart of
`include/bytecask.hpp` (#488).

Its third-party dependencies are fetched at build time, not vendored:
libpg_query (PostgreSQL licence, with its bundled protobuf-c, MIT/BSD),
TinyCC (LGPL-2.1, with the patch in `bytecaskdb-sql-layer/xmake.lua`) and, for
`sql_layer_server`, libuv (MIT). The layer is part
of the build only when configured with
`xmake f --sql_layer=y`, so configuring the engine fetches neither. Its own
workflow, `.github/workflows/sql-layer.yml`, configures it on and builds and
runs `sql_layer_tests`, under the sanitizers too; the engine's workflows
configure it off and do not run on a change to the layer alone. Its design documents are in `bytecaskdb-sql-layer/docs/`, and
what it guarantees is in `bytecaskdb-sql-layer/CONTRACT.md`, whose vocabulary
`.github/workflows/contract.yml` checks.

### MIT — Cluster Package (`bytecaskdb-cluster/`)

A library that lets any node of a cluster commit through one leader, for any
application of the engine. The design is in `bytecaskdb-cluster/docs/cluster_design.md`,
and the models it was checked with in `bytecaskdb-cluster/model-check/` (`README.md` there
says how to run them). Of the code, the messages, the term record
and the first part of the protocol core exist, in
`bytecaskdb-cluster/src/`; `bytecaskdb-cluster/docs/implementation_design.md` says how the
rest is divided. The library includes `include/bytecask.hpp` and nothing from the SQL layer
or the plugin; both may depend on it.

Its code is C++23 modules named `bytecask.cluster.<name>`, one interface unit each,
as the SQL layer's is. Only the public header is for C++20 and without modules,
because an application such as the plugin may build that way; the target
`cluster_header_cxx20` checks it.

The messages between nodes are Protocol Buffers (BSD-3-Clause), which xmake builds from
source with Abseil (Apache-2.0). The package is part of the build only with
`xmake f --cluster=y`, so configuring the engine fetches neither. Its own workflow,
`.github/workflows/cluster.yml`, runs `cluster_tests`, under the sanitizers too.

### GPL-2.0 — MariaDB Integration (`bytecaskdb-mariadb-plugin/`)

Files under `bytecaskdb-mariadb-plugin/` `#include` MariaDB server headers (`handler.h`,
`ha_proto.h`, etc.). Including those headers creates a GPL-2.0 boundary.
Every `.cc`/`.h` file in this directory is GPL-2.0 as required by the MariaDB
plugin API.

| Path | What it is |
|------|------------|
| `bytecaskdb-mariadb-plugin/ha_bytecaskdb.h` | Storage engine handler (MariaDB C++ API) |
| `bytecaskdb-mariadb-plugin/ha_bytecaskdb.cc` | Handler implementation |
| `bytecaskdb-mariadb-plugin/bytecaskdb_plugin.cc` | Plugin declaration (`maria_declare_plugin`) |
| `bytecaskdb-mariadb-plugin/key_encoding.{h,cc}` | MariaDB key → bytecask key encoding |
| `bytecaskdb-mariadb-plugin/row_encoding.{h,cc}` | MariaDB row → bytecask value encoding |
| `bytecaskdb-mariadb-plugin/CMakeLists.txt` | CMake build for the plugin |

`bytecaskdb/bytecask_hpp.cpp` is compiled by xmake into `libbytecask.a` (it
imports the C++23 `bytecask` module and must be built with the same toolchain
that produced the BMIs). The file is MIT-licensed — it contains no MariaDB
headers.

---

## Directory Layout

```
bytecask/
│
├── bytecaskdb/           # MIT — C++23 engine modules
│   ├── *.cppm            # C++23 module sources (import bytecask;)
│   └── bytecask.cpp      # Engine definition (module implementation unit)
│   └── bytecask_hpp.cpp   # bytecask.hpp's implementation (compiled by xmake into libbytecask.a)
│
├── include/              # MIT — public headers for out-of-tree consumers
│   └── bytecask.hpp      # PIMPL C++ header (no module imports, no MariaDB types)
│
├── bytecaskdb-mariadb-plugin/  # GPL-2.0 — MariaDB storage engine plugin
│   ├── CMakeLists.txt    # Standalone CMake build
│   ├── ha_bytecaskdb.h/cc
│   ├── bytecaskdb_plugin.cc
│   ├── key_encoding.h/cc
│   └── row_encoding.h/cc
│
├── bytecaskdb-sql-layer/ # MIT — SQL layer on the public API (#487)
│   ├── algebra/          # bc_plan.h (the one header), plan_api.cpp, runtime.cppm
│   ├── codec/ catalog/ sql/ plan/ api/   # bytecask.sql.* modules, one .cppm each
│   ├── plans/            # Hand-written plans, C
│   ├── tests/            # Catch2 tests; shared fixtures as bytecask.sql.tests.* modules
│   │   └── proof/        # Hypothesis state machine against PostgreSQL (docs/testing_design.md)
│   ├── python/           # bytecask_sql: the Python module the proof tests drive
│   ├── bench/            # sql_layer_bench: the plan API's fixed costs
│   ├── docs/             # The layer's design documents
│   ├── CONTRACT.md       # What the layer guarantees, with the tests that prove it
│   └── xmake.lua         # sql_layer, sql_layer_testing, sql_layer_tests, sql_layer_bench, bytecask_sql; libpg_query and TinyCC package rules
│
├── bytecaskdb-cluster/   # MIT — any node commits through one leader (being built)
│   ├── include/          # bytecask_cluster.hpp, the public header (C++20)
│   ├── proto/            # cluster.proto: the schema of the messages between nodes
│   ├── src/              # wire.cppm: the messages as types, and their bytes; term_record.cppm, store_record.cppm, recovery.cppm; bytecask_cluster.cpp: what the public header declares
│   ├── tests/ fuzz/      # cluster_tests; fuzz_cluster_wire and its seeds' generator
│   ├── docs/
│   ├── model-check/      # P models of the design, and proofs; run.py runs them all
│   ├── CONTRACT.md       # What the package guarantees, with what proves it
│   └── xmake.lua         # bytecask_cluster, cluster_tests, fuzz_cluster_wire
│
├── tests/                # MIT — engine tests (no MariaDB)
├── benchmarks/           # MIT — engine benchmarks
├── docs/                 # Documentation
├── scripts/              # Build and benchmark helper scripts
└── xmake.lua             # xmake build — bytecaskdb/, tests/, benchmarks/; bytecaskdb-cluster/xmake.lua with --cluster=y, bytecaskdb-sql-layer/xmake.lua with --sql_layer=y
```

`xmake.lua` builds `bytecaskdb/bytecask_hpp.cpp` into `libbytecask.a`. The
plugin is built independently with CMake, which consumes `libbytecask.a`
produced by xmake.

---

## Build Systems

Two independent build systems, for two independent concerns:

### xmake — Core Engine

Builds the C++23 engine. Targets:

| Target | Kind | Description |
|--------|------|-------------|
| `bytecask_tests` | binary | Test suite (Catch2) |
| `engine_bench` | binary | Engine benchmarks vs RocksDB |
| `bytecask_bench` | binary | Map structure benchmarks |
| `bytecask` | static lib | `libbytecask.a` — consumed by MariaDB CMake |
| `sql_layer` | static lib | `libsql_layer.a` — the `bytecask.sql.*` modules and `plan_api.cpp`, from `bytecaskdb-sql-layer/xmake.lua` |
| `sql_layer_testing` | static lib | `sql_layer` with `BYTECASK_SQL_TESTING`: adds the test-only calls; linked by `sql_layer_tests` and `bytecask_sql` |
| `sql_layer_tests` | binary | SQL layer tests (Catch2), from `bytecaskdb-sql-layer/xmake.lua` |
| `bytecask_cluster` | static lib | The `bytecask.cluster.*` modules, from `bytecaskdb-cluster/xmake.lua`; `cluster_proto` is what protoc generates for it |
| `cluster_tests` | binary | Cluster package tests (Catch2) |

The `bytecask` static target compiles `bytecaskdb/` sources plus
`bytecaskdb/bytecask_hpp.cpp` (the header's bridge to the modules).
`bytecask_tests` compiles both into the test binary itself, the bridge for
`tests/bytecask_hpp_test.cpp`.

Build:
```sh
xmake                         # builds tests (default)
xmake build bytecask          # produces libbytecask.a
```

### CMake — MariaDB Plugin

Builds the GPL storage engine plugin. Consumes `libbytecask.a` and
`include/bytecask.hpp`.

```sh
xmake build bytecask          # prerequisite: build the static lib first
cmake -S bytecaskdb-mariadb-plugin -B bytecaskdb-mariadb-plugin/build
cmake --build bytecaskdb-mariadb-plugin/build
```

Produces `ha_bytecaskdb.so`, installable via:
```sql
INSTALL PLUGIN bytecaskdb SONAME 'ha_bytecaskdb.so';
```

---

## The Header Bridge (`bytecaskdb/bytecask_hpp.cpp`)

`bytecask_hpp.cpp` sits at the boundary between the two license zones:

- It `#include`s only `include/bytecask.hpp` and `import`s only `bytecask`
- It contains **zero** MariaDB headers → it is MIT-clean
- It is compiled by xmake into `libbytecask.a` (it imports the C++23 module)

This means the GPL obligation comes only from MariaDB headers present in other
`bytecaskdb-mariadb-plugin/` files — not from `bytecask_hpp.cpp` itself. The file is MIT, but it
ends up inside the GPL-licensed shared object because `libbytecask.a` is linked
into the plugin.

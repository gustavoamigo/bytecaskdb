-- bytecaskdb-cluster: any node commits through one leader
-- (docs/cluster_design.md). On the engine's public header alone, MIT.

target("bytecask_cluster")
    set_kind("static")
    set_default(false)
    add_rules("bytecask.native_flags")
    add_deps("bytecask")
    add_files("src/*.cppm", {public = true})
    add_includedirs("include", "../include", {public = true})
    add_packages("crc32c", "zstd", {public = true})

-- The public header on its own: C++20, no modules.
target("cluster_header_cxx20")
    set_kind("object")
    set_default(false)
    set_languages("c++20")
    add_includedirs("include", "../include")
    add_files("tests/header/cxx20.cpp")
    set_policy("build.c++.modules", false)

-- xmake build cluster_tests && xmake run cluster_tests
target("cluster_tests")
    set_kind("binary")
    set_default(false)
    add_rules("bytecask.native_flags", "bytecask.catch2")
    add_deps("bytecask_cluster", "cluster_header_cxx20")
    add_files("tests/*.cpp")

-- scripts/run_fuzz.sh fuzz_cluster_wire
target("fuzz_cluster_wire")
    set_kind("binary")
    set_default(false)
    add_rules("bytecask.native_flags")
    add_deps("bytecask_cluster")
    add_files("fuzz/fuzz_cluster_wire.cpp")

-- The fuzzer's seeds, which are committed: xmake run gen_cluster_fuzz_corpus
target("gen_cluster_fuzz_corpus")
    set_kind("binary")
    set_default(false)
    add_rules("bytecask.native_flags")
    add_deps("bytecask_cluster")
    add_files("fuzz/gen_corpus.cpp")
    add_includedirs("tests")
    set_rundir("$(projectdir)")

-- bytecaskdb-cluster: any node commits through one leader
-- (docs/cluster_design.md). On the engine's public header alone, MIT.

target("bytecask_cluster")
    set_kind("static")
    set_default(false)
    -- The header is C++20, and so is the code behind it.
    set_languages("c++20")
    add_rules("bytecask.native_flags")
    add_deps("bytecask")
    add_files("src/*.cpp")
    add_includedirs("include", "../include", {public = true})
    add_packages("crc32c", "zstd", {public = true})
    set_policy("build.c++.modules", false)

-- xmake build cluster_tests && xmake run cluster_tests
target("cluster_tests")
    set_kind("binary")
    set_default(false)
    set_languages("c++20")
    add_rules("bytecask.native_flags", "bytecask.catch2")
    add_deps("bytecask_cluster")
    add_files("tests/*.cpp")
    add_includedirs("src")

-- scripts/run_fuzz.sh fuzz_cluster_wire
target("fuzz_cluster_wire")
    set_kind("binary")
    set_default(false)
    set_languages("c++20")
    add_rules("bytecask.native_flags")
    add_deps("bytecask_cluster")
    add_files("fuzz/fuzz_cluster_wire.cpp")
    add_includedirs("src")

-- The fuzzer's seeds, which are committed: xmake run gen_cluster_fuzz_corpus
target("gen_cluster_fuzz_corpus")
    set_kind("binary")
    set_default(false)
    set_languages("c++20")
    add_rules("bytecask.native_flags")
    add_deps("bytecask_cluster")
    add_files("fuzz/gen_corpus.cpp")
    add_includedirs("src", "tests")
    set_rundir("$(projectdir)")

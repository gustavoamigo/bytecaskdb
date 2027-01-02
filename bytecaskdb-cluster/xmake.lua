-- bytecaskdb-cluster: any node commits through one leader
-- (docs/cluster_design.md). On the engine's public header alone, MIT.

-- The same version gRPC is built with. A program can hold only one.
--
-- Under ASan and TSan it is built with the sanitizer, and Abseil with it. Their
-- headers lay out classes differently there, so code that is instrumented and a
-- library that is not disagree on the size of a message. The fuzzer's own flag
-- changes no layout. CLANG_TARGET_TRIPLE: as for zstd in the root xmake.lua.
local protobuf_configs = {}
local sanitizer = get_config("sanitizer") or ""
for _, name in ipairs({"address", "thread"}) do
    if sanitizer:find(name, 1, true) then
        local flags = {"-fsanitize=" .. name}
        local triple = os.getenv("CLANG_TARGET_TRIPLE")
        if triple then
            table.insert(flags, "--target=" .. triple)
        end
        protobuf_configs = {cflags = flags, cxflags = flags, ldflags = flags}
    end
end
add_requires("protobuf-cpp 36.2", {configs = protobuf_configs})
add_requireconfs("protobuf-cpp.abseil", {configs = protobuf_configs})

-- What protoc generates from the schema of the messages. Not public: only
-- src/wire.cppm includes it.
target("cluster_proto")
    set_kind("static")
    set_default(false)
    set_languages("c++23")
    set_warnings("none")
    set_policy("build.fence", true)
    set_policy("build.c++.modules", false)
    add_packages("protobuf-cpp", {public = true})
    add_rules("bytecask.native_flags", "protobuf.cpp")
    add_files("proto/*.proto", {
              proto_rootdir = "bytecaskdb-cluster/proto",
              proto_autogendir = "$(builddir)/cluster_proto"})
    add_sysincludedirs("$(builddir)/cluster_proto/bytecaskdb-cluster/proto", {public = true})

target("bytecask_cluster")
    set_kind("static")
    set_default(false)
    add_rules("bytecask.native_flags")
    add_deps("bytecask", "cluster_proto")
    add_files("src/*.cppm", {public = true})
    add_files("src/*.cpp")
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

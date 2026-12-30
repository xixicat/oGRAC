message(STATUS "build kernel_ut...")

include_directories(${CMAKE_SOURCE_DIR}/pkg/src/cluster)
include_directories(${CMAKE_SOURCE_DIR}/pkg/src/rc)
include_directories(${CMAKE_SOURCE_DIR}/pkg/src/kernel/include)
include_directories(${CMAKE_SOURCE_DIR}/pkg/src/ogsql)
include_directories(${CMAKE_SOURCE_DIR}/pkg/src/server)
set(KNL_UT_SOURCE ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/kernel_test_main.cpp
                ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/kernel_heap_test.cpp)

#add_compile_options(-fno-common)
add_compile_options(-Wall -fpermissive)

#add_link_options(-Wl, -Bsymbolic)
add_link_options(-rdynamic)

add_executable(knl_test ${KNL_UT_SOURCE})
set_target_properties(knl_test PROPERTIES LINKER_LANGUAGE "CXX")

target_link_libraries(knl_test 
                     -Wl,--start-group 
                     gtest mockcpp gmock ogtms ogcms ogprotocol m rt dl z zstd lz4
                     ogcmssrc ogclient ogrc ogcommon ogmes ogfdsa ogcluster
                     ogserver ogkernel ogracsql pthread  z 
                     -Wl,--end-group)
target_compile_definitions(knl_test PRIVATE -DOG_LIB_VERSION=${DD_OG_LIB_VERSION})
target_compile_definitions(knl_test PRIVATE -DGETDBVERSION=${DD_GETDBVERSION})

# Graph id checks do not start an instance and do not link ogkernel.
add_executable(knl_graph_id_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_id_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_id.c)
target_include_directories(knl_graph_id_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_id_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_layout_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_layout_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_def.c)
target_include_directories(knl_graph_layout_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_layout_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_extent_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_extent_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_extent.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c)
target_include_directories(knl_graph_extent_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_extent_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_slot_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_slot_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_slot.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c)
target_include_directories(knl_graph_slot_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_slot_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_edge_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_edge_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_freedir.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_packed.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_adj.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_id.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c)
target_include_directories(knl_graph_edge_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_edge_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_excl_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_excl_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_excl.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_packed.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_freedir.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_id.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c)
target_include_directories(knl_graph_excl_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_excl_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_shard_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_shard_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_shard.c)
target_include_directories(knl_graph_shard_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_shard_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_reclaim_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_reclaim_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_reclaim.c)
target_include_directories(knl_graph_reclaim_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_reclaim_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_inline_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_inline_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_inline.c)
target_include_directories(knl_graph_inline_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_inline_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_page_check_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_page_check_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c)
target_include_directories(knl_graph_page_check_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_page_check_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_compat_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_compat_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c)
target_include_directories(knl_graph_compat_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_compat_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_cluster_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_cluster_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_cluster.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_extent.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_id.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_compat.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_layout.c)
target_include_directories(knl_graph_cluster_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/upgrade_check
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_cluster_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})

add_executable(knl_graph_catalog_ddl_test
    ${CMAKE_SOURCE_DIR}/pkg/test/unit_test/ut/kernel/graph_catalog_ddl_test.c
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph/knl_graph_catalog.c)
target_include_directories(knl_graph_catalog_ddl_test PRIVATE
    ${CMAKE_SOURCE_DIR}/pkg/src/kernel/graph
    ${CMAKE_SOURCE_DIR}/pkg/src/common
    ${CMAKE_SOURCE_DIR}/platform/huawei_security/include)
set_target_properties(knl_graph_catalog_ddl_test PROPERTIES
    LINKER_LANGUAGE "C"
    RUNTIME_OUTPUT_DIRECTORY ${OGRACDB_BIN})
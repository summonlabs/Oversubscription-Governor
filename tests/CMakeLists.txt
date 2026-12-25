set(OVERSUB_TESTS
  core_tests
  property_tests
  adversarial_tests
  concurrency_tests
  persistence_tests
  net_tests
)

find_package(Threads REQUIRED)

foreach(t ${OVERSUB_TESTS})
  add_executable(${t} src/main.cpp src/${t}.cpp)
  target_link_libraries(${t} PRIVATE OversubscriptionGovernor::OversubscriptionGovernor Threads::Threads)
  target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src)
  add_test(NAME ${t} COMMAND ${t})
endforeach()

if(OVERSUB_BUILD_DIST)
  add_executable(distributed_tests src/main.cpp src/distributed_tests.cpp)
  target_link_libraries(distributed_tests PRIVATE OversubscriptionGovernorDist Threads::Threads)
  target_include_directories(distributed_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/dist)
  target_compile_definitions(distributed_tests PRIVATE OVERSUB_DIST_BINARY="$<TARGET_FILE:oversub_dist>")
  add_dependencies(distributed_tests oversub_dist)
  add_test(NAME distributed_tests COMMAND distributed_tests)
endif()

# One case for each documented promise that was once broken.
foreach(part storage network engine governor)
  add_executable(contract_${part}_tests src/main.cpp src/contract_${part}_tests.cpp)
  target_link_libraries(contract_${part}_tests PRIVATE
    OversubscriptionGovernor::OversubscriptionGovernor Threads::Threads)
  target_include_directories(contract_${part}_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_CURRENT_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/dist)
  if(OVERSUB_BUILD_DIST)
    target_link_libraries(contract_${part}_tests PRIVATE OversubscriptionGovernorDist)
    target_compile_definitions(contract_${part}_tests PRIVATE OVERSUB_DIST_BINARY="$<TARGET_FILE:oversub_dist>")
    add_dependencies(contract_${part}_tests oversub_dist)
  endif()
  if(OVERSUB_BUILD_CLI)
    target_compile_definitions(contract_${part}_tests PRIVATE OVERSUB_CLI_BINARY="$<TARGET_FILE:oversub_cli>")
    add_dependencies(contract_${part}_tests oversub_cli)
  endif()
  if(OVERSUB_BUILD_BENCHMARKS)
    target_compile_definitions(contract_${part}_tests PRIVATE OVERSUB_BENCH_BINARY="$<TARGET_FILE:oversub_bench>")
    add_dependencies(contract_${part}_tests oversub_bench)
  endif()
  add_test(NAME contract_${part}_tests COMMAND contract_${part}_tests)
endforeach()

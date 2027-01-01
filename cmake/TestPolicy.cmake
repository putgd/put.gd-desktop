# The shared test include directory and CTest scheduling, applied
# once every test is registered (the end of the top-level CMakeLists.txt).

if(NOT BUILD_TESTING)
  return()
endif()

# Every test target can include tests/fixtures/Waits.h as "fixtures/Waits.h".
get_property(putgd_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(target IN LISTS putgd_targets)
  get_target_property(putgd_target_type ${target} TYPE)
  if(putgd_target_type MATCHES "^(EXECUTABLE|MODULE_LIBRARY|SHARED_LIBRARY|STATIC_LIBRARY|OBJECT_LIBRARY)$"
      AND target MATCHES "^(test|bench)_")
    target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/tests")
  endif()
endforeach()

get_property(putgd_tests DIRECTORY PROPERTY TESTS)

# A test's TIMEOUT is a hang guard, a budget like its waits: CI scales both
# (PUTGD_TEST_TIME_SCALE at run time, this at configure time) so a test whose
# waits stretch on a loaded runner is not cut off by CTest instead.
set(PUTGD_TEST_TIMEOUT_SCALE 1 CACHE STRING "Whole number that multiplies every explicit test TIMEOUT")
if(NOT PUTGD_TEST_TIMEOUT_SCALE MATCHES "^[1-9][0-9]*$")
  message(FATAL_ERROR "PUTGD_TEST_TIMEOUT_SCALE must be a whole number of at least 1")
endif()
if(PUTGD_TEST_TIMEOUT_SCALE GREATER 1)
  foreach(test IN LISTS putgd_tests)
    get_test_property(${test} TIMEOUT putgd_timeout)
    if(putgd_timeout)
      math(EXPR putgd_timeout "${putgd_timeout} * ${PUTGD_TEST_TIMEOUT_SCALE}")
      set_tests_properties(${test} PROPERTIES TIMEOUT ${putgd_timeout})
    endif()
  endforeach()
endif()

# CPU-bound tests share the runner's cores. tools/ci/ctest_cpu_profile.py ran
# every test alone on a four-core builder (k72, 2026-10-22): 102 tests used
# 261 s of CPU in 822 s, a third of a core on average. A test that keeps at
# least half a core busy for two seconds or more joins the `cpu` pool, with
# one slot per core it uses (export_av_sync_contract: 1.7 cores, two slots).
# With tools/ci/ctest-resources.json (three slots) CTest runs at most three
# cores' worth of them at once while the mostly idle tests keep the rest.
# Without a resource spec, as in a plain local `ctest`, this has no effect.
foreach(test b2_integration gcs_integration gdrive_integration dropbox_integration catbox_integration imgur_integration collision_policy_integration diagnostics_bundle_contract
    edit_operations_integration editor_contract history_contract image_job_integration
    s3_delete_integration s3_integration s3_multipart_integration
    sensitive_check_integration version_contract)
  if(TEST ${test})
    set_tests_properties(${test} PROPERTIES RESOURCE_GROUPS "cpu:1")
  endif()
endforeach()
if(TEST export_av_sync_contract)
  set_tests_properties(export_av_sync_contract PROPERTIES RESOURCE_GROUPS "cpu:2")
endif()
# Alone it keeps 3.1 of four cores busy (2026-12-22), and the helper gets 16 s to read its 4K page. Beside other tests
# the helper stopped early (#1718), so nothing runs next to it, also without a resource spec or when CTest puts it first.
# The sensitive text check's 4K capture has the same limit.
foreach(test ocr_confinement_integration sensitive_check_large_capture_integration)
  if(TEST ${test})
    set_tests_properties(${test} PROPERTIES RUN_SERIAL TRUE)
  endif()
endforeach()

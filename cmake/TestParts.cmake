# putgd_add_test_parts(NAME TARGET COUNT TIMEOUT SECONDS ENVIRONMENT VARIABLE...) registers one QtTest program as
# COUNT tests (at most 9), NAME_part_a and so on, which can run side by side. TARGET has PUTGD_TEST_MAIN_IN_PARTS
# (tests/fixtures/Parts.h), which shares out its test functions: each one runs in exactly one part.
function(putgd_add_test_parts name target count)
  cmake_parse_arguments(PARSE_ARGV 3 parts "" "TIMEOUT" "ENVIRONMENT")
  foreach(index RANGE 1 ${count})
    # A letter, so that a filter such as gui_settings_[a-z_]+ still finds every part.
    string(SUBSTRING "_abcdefghi" ${index} 1 letter)
    add_test(NAME ${name}_part_${letter} COMMAND ${target})
    set_tests_properties(${name}_part_${letter} PROPERTIES
      ENVIRONMENT "PUTGD_TEST_PART=${index}/${count};${parts_ENVIRONMENT}" TIMEOUT ${parts_TIMEOUT})
  endforeach()
endfunction()

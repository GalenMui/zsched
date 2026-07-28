# CMake generated Testfile for 
# Source directory: /home/galenmui/projects/xsched
# Build directory: /home/galenmui/projects/xsched/build-asan
# 
# This file includes the relevant testing commands required for 
# testing this directory and lists subdirectories to be tested as well.
add_test(test_state "/home/galenmui/projects/xsched/build-asan/test_state")
set_tests_properties(test_state PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;86;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_policy "/home/galenmui/projects/xsched/build-asan/test_policy")
set_tests_properties(test_policy PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;87;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_container "/home/galenmui/projects/xsched/build-asan/test_container")
set_tests_properties(test_container PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;88;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_runtime "/home/galenmui/projects/xsched/build-asan/test_runtime")
set_tests_properties(test_runtime PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;89;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_preemption "/home/galenmui/projects/xsched/build-asan/test_preemption")
set_tests_properties(test_preemption PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;90;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_concurrency "/home/galenmui/projects/xsched/build-asan/test_concurrency")
set_tests_properties(test_concurrency PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;91;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(test_faults "/home/galenmui/projects/xsched/build-asan/test_faults")
set_tests_properties(test_faults PROPERTIES  TIMEOUT "120" _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;82;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;92;zs_add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")
add_test(rtl_preempt_equivalence "/usr/bin/cmake" "--build" "/home/galenmui/projects/xsched/build-asan" "--target" "rtl-sim")
set_tests_properties(rtl_preempt_equivalence PROPERTIES  _BACKTRACE_TRIPLES "/home/galenmui/projects/xsched/CMakeLists.txt;117;add_test;/home/galenmui/projects/xsched/CMakeLists.txt;0;")

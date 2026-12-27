# Top-level ESP-IDF project file for Bugne.
cmake_minimum_required(VERSION 3.22)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(bugne)

# At -O2, GCC's deeper maybe-uninitialized analysis raises a false positive in the
# vendored sendspin-cpp (std::optional<std::string> in GroupUpdateObject), which
# IDF's default -Werror=maybe-uninitialized turns into a build failure. Keep the
# warning but do not treat it as an error so the optimized build links.
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=maybe-uninitialized" APPEND)
# Same class of false positive since sendspin-cpp 0.7.0: GCC 14 flags a range-for
# over an ArduinoJson JsonArrayConst returned by value (protocol.cpp
# supported_commands) as a dangling reference. It is not (the array is a view).
idf_build_set_property(COMPILE_OPTIONS "-Wno-error=dangling-reference" APPEND)


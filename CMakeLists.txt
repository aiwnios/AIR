cmake_minimum_required(VERSION 3.16)
project(air VERSION 0.1.0 LANGUAGES C)

# The compiler extraction under compiler/ is the only implementation built
# by this distribution. Root-level historical sources are not build inputs.
include(CTest)
set(AIR_STANDALONE_REPO_ROOT ON)
add_subdirectory(compiler)

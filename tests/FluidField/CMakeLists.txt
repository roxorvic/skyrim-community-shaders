# Fluid Field fog solver referee: runs the real FogSolver and HLSL on a WARP (software)
# D3D11 device over made-up ground and checks the fog layer's rules.
#
# Standalone on purpose, so it needs no vcpkg and stays out of the plugin build:
#   cmake -S tests/FluidField -B build/FluidFieldTest
#   cmake --build build/FluidFieldTest --config Release
#   ctest --test-dir build/FluidFieldTest -C Release --output-on-failure
cmake_minimum_required(VERSION 3.21)
project(FluidFieldSolverTest LANGUAGES CXX)

set(REPO_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../..)

add_executable(
    FluidFieldSolverTest
    SolverTest.cpp
    ${REPO_ROOT}/src/Features/FluidField/FogSolver.cpp
)
target_compile_features(FluidFieldSolverTest PRIVATE cxx_std_23)
target_compile_options(FluidFieldSolverTest PRIVATE /W4 /permissive- /EHsc)
target_include_directories(
    FluidFieldSolverTest
    PRIVATE ${REPO_ROOT}/src/Features
)
target_compile_definitions(
    FluidFieldSolverTest
    PRIVATE
        FLUIDFIELD_SHADER_DIR="${REPO_ROOT}/features/Ground Fog/Shaders"
        FLUIDFIELD_COMMON_SHADER_DIR="${REPO_ROOT}/package/Shaders"
        NOMINMAX
        WIN32_LEAN_AND_MEAN
)
target_link_libraries(FluidFieldSolverTest PRIVATE d3d11 d3dcompiler windowsapp)

# 5a2: the ground tile build offline (GroundBuild), on built-in cases or a job the game dumped
# 5g: GroundBuildTest takes stb's headers from the plugin build's vcpkg tree (build/ALL)
find_path(
    STB_INCLUDE_DIR
    stb_image_write.h
    HINTS
        "${REPO_ROOT}/build/ALL/vcpkg_installed/x64-windows-static-md-release/include"
    REQUIRED
)
add_executable(
    GroundBuildTest
    GroundBuildTest.cpp
    ${REPO_ROOT}/src/Features/FluidField/GroundBuild.cpp
)
target_compile_features(GroundBuildTest PRIVATE cxx_std_23)
target_compile_options(GroundBuildTest PRIVATE /W4 /permissive- /EHsc)
target_include_directories(
    GroundBuildTest
    PRIVATE ${REPO_ROOT}/src/Features ${STB_INCLUDE_DIR}
)
target_compile_definitions(GroundBuildTest PRIVATE NOMINMAX)

enable_testing()
add_test(NAME FluidFieldSolverTest COMMAND FluidFieldSolverTest)
add_test(NAME GroundBuildTest COMMAND GroundBuildTest)

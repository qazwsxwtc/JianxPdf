cmake_minimum_required(VERSION 3.21)
# 产品名 JianxPdf；界面产物文件名是 JianxPdf.exe（target 名仍为 jianxpdf_ui，避免动脚本与 web 壳）
project(JianxPdf VERSION 0.0.12 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# 顶层开关。core 永远不依赖 Qt，所以即使不装 Qt 也能单独构建 CLI / C 库。
# ---------------------------------------------------------------------------
option(JIANXPDF_BUILD_UI "构建 Qt 界面" ON)
option(JIANXPDF_BUILD_CLI "构建命令行工具" ON)
option(JIANXPDF_BUILD_CAPI "构建 C ABI 动态库（供 web 壳调用）" ON)
option(JIANXPDF_BUILD_TESTS "构建测试" ON)
option(JIANXPDF_WITH_MUPDF "链接 MuPDF 实现真实 PDF 能力" OFF)
# 发布通道：现在 GitHub 上发的是 prerelease；开始发正式版时设 OFF。
# 打开时版本检查会收预发布版，并把同号的正式版也当作升级（预发布 → 正式版）。
option(JIANXPDF_PRERELEASE "当前构建按 GitHub prerelease 发布" ON)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(MSVC)
    add_compile_options(/utf-8 /MP /W3)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN UNICODE _UNICODE
                            _WIN32_WINNT=0x0A00)
endif()

set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/bin)
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/lib)

if(MSVC)
    # Debug/Release 都落到 bin/ 下同一层，省得拷 DLL 时找错目录
    foreach(cfg ${CMAKE_CONFIGURATION_TYPES})
        string(TOUPPER ${cfg} CFG)
        set(CMAKE_RUNTIME_OUTPUT_DIRECTORY_${CFG} ${CMAKE_BINARY_DIR}/bin)
    endforeach()
endif()

add_subdirectory(core)

if(JIANXPDF_BUILD_CLI)
    add_subdirectory(cli)
endif()

if(JIANXPDF_BUILD_UI)
    add_subdirectory(ui)
endif()

if(JIANXPDF_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

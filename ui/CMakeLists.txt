set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# PrintSupport 只给「打印」窗口用：QPrinter / QPrinterInfo / QPrintPreviewWidget 都从这儿来
find_package(Qt6 REQUIRED COMPONENTS Widgets Concurrent Network PrintSupport)

# 主程序和冒烟测试共用同一份界面源码清单（五个文档级工具是各自独立的对话框）
set(JIANXPDF_UI_SOURCES
    MainWindow.cpp
    MainWindow.h
    PdfViewWidget.cpp
    PdfViewWidget.h
    PageEditorDialog.cpp
    PageEditorDialog.h
    ConvertDialog.cpp
    ConvertDialog.h
    MergeDialog.cpp
    MergeDialog.h
    SplitDialog.cpp
    SplitDialog.h
    ExtractDialog.cpp
    ExtractDialog.h
    MetadataDialog.cpp
    MetadataDialog.h
    SecurityDialog.cpp
    SecurityDialog.h
    SignatureDialog.cpp
    SignatureDialog.h
    SignImageDialog.cpp
    SignImageDialog.h
    SignaturePad.cpp
    SignaturePad.h
    CompressDialog.cpp
    CompressDialog.h
    WatermarkDialog.cpp
    WatermarkDialog.h
    RedactDialog.cpp
    RedactDialog.h
    ImageToPdfDialog.cpp
    ImageToPdfDialog.h
    OcrDialog.cpp
    OcrDialog.h
    PrintDialog.cpp
    PrintDialog.h
    BatchDialog.cpp
    BatchDialog.h
    EditDialogs.cpp
    EditDialogs.h
    DropListWidget.cpp
    DropListWidget.h
    AppIcon.cpp
    AppIcon.h
    UpdateChecker.cpp
    UpdateChecker.h
    LibreOfficeDownloader.cpp
    LibreOfficeDownloader.h
    DialogCommon.h
)

# 资源：logo（png 给界面用，ico 给窗口/托盘多尺寸用）+ Windows exe 图标
# rc 里的相对路径 "JianxPdf.ico" 靠下面这条 include 目录解析
#
# exe 的版本资源（资源管理器“属性→详细信息”、安装器、杀软读的都是它）由模板生成，
# 版本号同样只认 project(VERSION) 一处，避免和「关于」窗口里的版本对不上。
string(REPLACE "." ";" JIANXPDF_VERSION_PARTS "${PROJECT_VERSION}")
list(GET JIANXPDF_VERSION_PARTS 0 JIANXPDF_VERSION_MAJOR)
list(GET JIANXPDF_VERSION_PARTS 1 JIANXPDF_VERSION_MINOR)
list(GET JIANXPDF_VERSION_PARTS 2 JIANXPDF_VERSION_PATCH)
set(JIANXPDF_UI_RC "${CMAKE_CURRENT_BINARY_DIR}/JianxPdf.rc")
configure_file(resources/JianxPdf.rc.in "${JIANXPDF_UI_RC}" @ONLY)

set(JIANXPDF_UI_RESOURCES
    resources/icons.qrc
    ${JIANXPDF_UI_RC}
)

add_executable(jianxpdf_ui WIN32
    main.cpp
    ${JIANXPDF_UI_SOURCES}
    ${JIANXPDF_UI_RESOURCES}
)
# rc.exe 不会去源目录找图标，显式把 resources 目录交给它
set_source_files_properties(${JIANXPDF_UI_RC} PROPERTIES
    INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/resources")
# 产物文件名 = 产品名：JianxPdf.exe（target 名保持 jianxpdf_ui，脚本与冒烟引用不用动）
set_target_properties(jianxpdf_ui PROPERTIES OUTPUT_NAME "JianxPdf")

target_link_libraries(jianxpdf_ui PRIVATE Qt6::Widgets Qt6::Concurrent Qt6::Network Qt6::PrintSupport jianxpdf_core)
# 「关于」窗口里的版本号取自 project(VERSION)，只改 CMakeLists 一处
target_compile_definitions(jianxpdf_ui PRIVATE JIANXPDF_APP_VERSION="${PROJECT_VERSION}")
# 发布通道：prerelease 构建收预发布版更新，也能识别"同号正式版已发布"
if(JIANXPDF_PRERELEASE)
    target_compile_definitions(jianxpdf_ui PRIVATE JIANXPDF_APP_PRERELEASE=1)
endif()

# 界面冒烟测试：真实构造主窗口与各对话框，验证菜单/停靠/校验逻辑不崩。
# 默认不编；要跑时加 -DJIANXPDF_BUILD_UI_SMOKE=ON 并构建 jianxpdf_ui_smoke。
option(JIANXPDF_BUILD_UI_SMOKE "构建 Qt 界面的冒烟测试" OFF)
if(JIANXPDF_BUILD_UI_SMOKE)
    add_executable(jianxpdf_ui_smoke
        ui_smoke.cpp
        ${JIANXPDF_UI_SOURCES}
        resources/icons.qrc        # 冒烟也要能取到 logo（不链 rc，冒烟不需要 exe 图标）
    )
    target_link_libraries(jianxpdf_ui_smoke PRIVATE Qt6::Widgets Qt6::Concurrent Qt6::Network Qt6::PrintSupport jianxpdf_core)
target_compile_definitions(jianxpdf_ui_smoke PRIVATE JIANXPDF_APP_VERSION="${PROJECT_VERSION}")
    if(JIANXPDF_PRERELEASE)
        target_compile_definitions(jianxpdf_ui_smoke PRIVATE JIANXPDF_APP_PRERELEASE=1)
    endif()
    if(MSVC)
        target_compile_options(jianxpdf_ui_smoke PRIVATE /utf-8)
    endif()
endif()

if(MSVC)
    target_compile_options(jianxpdf_ui PRIVATE /utf-8)
endif()

# 用 windeployqt 收集 Qt 运行库（构建后可选执行一次，脚本见 scripts/deploy.ps1）

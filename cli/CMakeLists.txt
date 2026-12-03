add_executable(jianxpdf_cli main.cpp)
# 产物文件名：JianxPdf-cli.exe（和界面程序 JianxPdf.exe 区分开）
set_target_properties(jianxpdf_cli PROPERTIES OUTPUT_NAME "JianxPdf-cli")
target_link_libraries(jianxpdf_cli PRIVATE jianxpdf_core)
if(MSVC)
    target_compile_options(jianxpdf_cli PRIVATE /utf-8)
endif()

# 配置模板跟 exe 放一起，改一份就能用（不用重新编译）
if(EXISTS ${PROJECT_SOURCE_DIR}/config/JianxPdf.ini.example)
    add_custom_command(TARGET jianxpdf_cli POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${PROJECT_SOURCE_DIR}/config/JianxPdf.ini.example
                $<TARGET_FILE_DIR:jianxpdf_cli>/JianxPdf.ini.example)
endif()

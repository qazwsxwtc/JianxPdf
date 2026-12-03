add_executable(jianpdf_cli main.cpp)
# 产物文件名：JianPdf-cli.exe（和界面程序 JianPdf.exe 区分开）
set_target_properties(jianpdf_cli PROPERTIES OUTPUT_NAME "JianPdf-cli")
target_link_libraries(jianpdf_cli PRIVATE jianpdf_core)
if(MSVC)
    target_compile_options(jianpdf_cli PRIVATE /utf-8)
endif()

# 配置模板跟 exe 放一起，改一份就能用（不用重新编译）
if(EXISTS ${PROJECT_SOURCE_DIR}/config/JianPdf.ini.example)
    add_custom_command(TARGET jianpdf_cli POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                ${PROJECT_SOURCE_DIR}/config/JianPdf.ini.example
                $<TARGET_FILE_DIR:jianpdf_cli>/JianPdf.ini.example)
endif()

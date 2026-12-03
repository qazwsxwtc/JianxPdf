add_executable(jianxpdf_tests smoke_test.cpp)
target_link_libraries(jianxpdf_tests PRIVATE jianxpdf_core)
add_test(NAME jianxpdf_smoke COMMAND jianxpdf_tests)

# 红敏脱敏要真的写 PDF、读文字层，只有链上 MuPDF 的构建才编
if(JIANXPDF_WITH_MUPDF)
    add_executable(jianxpdf_redact_test redact_test.cpp)
    target_link_libraries(jianxpdf_redact_test PRIVATE jianxpdf_core)
    add_test(NAME jianxpdf_redact COMMAND jianxpdf_redact_test)

    # 手写签名（图片盖章）：造图 → 贴到页面 → 渲染回来查像素
    add_executable(jianxpdf_stamp_image_test stamp_image_test.cpp)
    target_link_libraries(jianxpdf_stamp_image_test PRIVATE jianxpdf_core)
    add_test(NAME jianxpdf_stamp_image COMMAND jianxpdf_stamp_image_test)

    # 批注：11 种类型的新建 / 列举 / 修改 / 删除，全部渲染回来查像素
    add_executable(jianxpdf_annot_test annot_test.cpp)
    target_link_libraries(jianxpdf_annot_test PRIVATE jianxpdf_core)
    add_test(NAME jianxpdf_annot COMMAND jianxpdf_annot_test)
endif()

# 数字签名要现场造证书、真签一份文件，需要 MuPDF + OpenSSL 同时在场
if(JIANXPDF_WITH_MUPDF AND JIANXPDF_WITH_OPENSSL)
    # OpenSSL::Crypto 是 core 目录里的导入目标，tests 是兄弟目录，得自己找一次
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(OpenSSL_FOUND)
        add_executable(jianxpdf_sign_test sign_test.cpp)
        target_link_libraries(jianxpdf_sign_test PRIVATE jianxpdf_core)
        add_test(NAME jianxpdf_sign COMMAND jianxpdf_sign_test)
    endif()
endif()

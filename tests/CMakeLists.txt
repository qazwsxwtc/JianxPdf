add_executable(jianpdf_tests smoke_test.cpp)
target_link_libraries(jianpdf_tests PRIVATE jianpdf_core)
add_test(NAME jianpdf_smoke COMMAND jianpdf_tests)

# 红敏脱敏要真的写 PDF、读文字层，只有链上 MuPDF 的构建才编
if(JIANPDF_WITH_MUPDF)
    add_executable(jianpdf_redact_test redact_test.cpp)
    target_link_libraries(jianpdf_redact_test PRIVATE jianpdf_core)
    add_test(NAME jianpdf_redact COMMAND jianpdf_redact_test)

    # 手写签名（图片盖章）：造图 → 贴到页面 → 渲染回来查像素
    add_executable(jianpdf_stamp_image_test stamp_image_test.cpp)
    target_link_libraries(jianpdf_stamp_image_test PRIVATE jianpdf_core)
    add_test(NAME jianpdf_stamp_image COMMAND jianpdf_stamp_image_test)
endif()

# 数字签名要现场造证书、真签一份文件，需要 MuPDF + OpenSSL 同时在场
if(JIANPDF_WITH_MUPDF AND JIANPDF_WITH_OPENSSL)
    # OpenSSL::Crypto 是 core 目录里的导入目标，tests 是兄弟目录，得自己找一次
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(OpenSSL_FOUND)
        add_executable(jianpdf_sign_test sign_test.cpp)
        target_link_libraries(jianpdf_sign_test PRIVATE jianpdf_core)
        add_test(NAME jianpdf_sign COMMAND jianpdf_sign_test)
    endif()
endif()

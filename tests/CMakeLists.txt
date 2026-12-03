add_executable(pdfword_tests smoke_test.cpp)
target_link_libraries(pdfword_tests PRIVATE pdfword_core)
add_test(NAME pdfword_smoke COMMAND pdfword_tests)

# 红敏脱敏要真的写 PDF、读文字层，只有链上 MuPDF 的构建才编
if(PDFWORD_WITH_MUPDF)
    add_executable(pdfword_redact_test redact_test.cpp)
    target_link_libraries(pdfword_redact_test PRIVATE pdfword_core)
    add_test(NAME pdfword_redact COMMAND pdfword_redact_test)

    # 手写签名（图片盖章）：造图 → 贴到页面 → 渲染回来查像素
    add_executable(pdfword_stamp_image_test stamp_image_test.cpp)
    target_link_libraries(pdfword_stamp_image_test PRIVATE pdfword_core)
    add_test(NAME pdfword_stamp_image COMMAND pdfword_stamp_image_test)
endif()

# 数字签名要现场造证书、真签一份文件，需要 MuPDF + OpenSSL 同时在场
if(PDFWORD_WITH_MUPDF AND PDFWORD_WITH_OPENSSL)
    # OpenSSL::Crypto 是 core 目录里的导入目标，tests 是兄弟目录，得自己找一次
    find_package(OpenSSL QUIET COMPONENTS Crypto)
    if(OpenSSL_FOUND)
        add_executable(pdfword_sign_test sign_test.cpp)
        target_link_libraries(pdfword_sign_test PRIVATE pdfword_core)
        add_test(NAME pdfword_sign COMMAND pdfword_sign_test)
    endif()
endif()

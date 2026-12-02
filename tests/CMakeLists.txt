add_executable(pdfword_tests smoke_test.cpp)
target_link_libraries(pdfword_tests PRIVATE pdfword_core)
add_test(NAME pdfword_smoke COMMAND pdfword_tests)

# 红敏脱敏要真的写 PDF、读文字层，只有链上 MuPDF 的构建才编
if(PDFWORD_WITH_MUPDF)
    add_executable(pdfword_redact_test redact_test.cpp)
    target_link_libraries(pdfword_redact_test PRIVATE pdfword_core)
    add_test(NAME pdfword_redact COMMAND pdfword_redact_test)
endif()

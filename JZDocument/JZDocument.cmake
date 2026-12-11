set(JZDOCUMENT_SOURCES
    JZDocumentInternal.h
    JZDocumentInternal.cpp
    JZDocxReader.cpp
    JZXlsxReader.cpp
    JZPdfBackend.cpp
    JZCsv.h
    JZCsv.cpp
    # 对外 API: jzdoc::Factory + Document(outline/section/search)
    JZDocApi.h
    JZDocApi.cpp
    # 结构快照(DTO): 后端输出 / jzpdf JSON 契约 / 测试基线
    JZDocSnapshot.h
    JZDocSnapshot.cpp
    # HTML 正文清洗(HTML -> 纯文本): 纯内容处理, 不碰网络/文件; web_fetch 等复用
    JZHtmlText.h
    JZHtmlText.cpp
    # 纯文本 / Markdown: 与 docx/xlsx 同一套 JZDocResult(段落 / 标题层级 / 代码块 / 表格)
    JZTextReader.cpp
)

convert_to_abs_paths(JZDOCUMENT_SOURCES)

# 添加到目标
target_sources(${JZ_MODULE_TARGET} PRIVATE ${JZDOCUMENT_SOURCES})
target_include_directories(${JZ_MODULE_TARGET} PUBLIC "${CMAKE_CURRENT_LIST_DIR}")

add_executable(epub_manga_perf EpubMangaPerfTest.cpp)
target_include_directories(epub_manga_perf PRIVATE stubs ${REPO_ROOT}/lib/Epub ${REPO_ROOT}/lib/Memory)
add_test(NAME epub_manga_perf COMMAND epub_manga_perf)

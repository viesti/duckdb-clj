cmake_minimum_required(VERSION 3.5...3.29)
project(CljQueryExtension)

set(CLJ_QUERY_SOURCES src/clj_query_extension.cpp src/clj_reader.cpp src/clj_tokenizer.cpp
                      src/clj_transformer.cpp)
set_extension_version_sources(clj_query src/clj_query_extension.cpp)
build_extension_library(clj_query ${CLJ_QUERY_SOURCES})

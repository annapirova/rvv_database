create_project_lib(Table "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_include_directories(Table PUBLIC
    "${CMAKE_SOURCE_DIR}/itlab_db/include"
    "${CMAKE_SOURCE_DIR}/itlab_db/FastBPlusTree/include")
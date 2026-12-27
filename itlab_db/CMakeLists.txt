add_subdirectory(Table)
add_subdirectory(FastBPlusTree)
add_subdirectory(ARTree)
#create_project_lib(itlab_db "${CMAKE_CURRENT_SOURCE_DIR}/include")

create_project_lib_advanced(test_lib 
    WITH_SQL 
    INCLUDES "${CMAKE_CURRENT_SOURCE_DIR}/include"
             "${CMAKE_CURRENT_SOURCE_DIR}/Table/include"
             "${CMAKE_CURRENT_SOURCE_DIR}/FastBPlusTree/include"
)

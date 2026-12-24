add_subdirectory(base)
add_subdirectory(cost)
add_subdirectory(engine)
add_subdirectory(metadata)
add_subdirectory(operators)
add_subdirectory(optimizer)
add_subdirectory(search)
add_subdirectory(translate)
add_subdirectory(xforms)

set(ALL_OBJECT_FILES
    ${ALL_OBJECT_FILES}
    PARENT_SCOPE)

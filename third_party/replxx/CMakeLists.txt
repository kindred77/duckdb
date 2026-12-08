add_library(replxx STATIC
  src/ConvertUTF.cpp src/conversion.cxx src/escape.cxx src/history.cxx
  src/prompt.cxx src/replxx.cxx src/replxx_impl.cxx src/terminal.cxx
  src/util.cxx src/wcwidth.cpp src/windows.cxx)
add_library(replxx::replxx ALIAS replxx)
target_include_directories(replxx PUBLIC include PRIVATE src)
target_compile_definitions(replxx PUBLIC REPLXX_STATIC)
target_link_libraries(replxx PUBLIC Threads::Threads)
set_target_properties(replxx PROPERTIES POSITION_INDEPENDENT_CODE ON)

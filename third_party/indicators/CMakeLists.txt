add_library(indicators INTERFACE)
add_library(indicators::indicators ALIAS indicators)
target_include_directories(indicators INTERFACE include)

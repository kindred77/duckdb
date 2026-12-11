set pagination off
set auto-solib-add off
set breakpoint pending on
set print thread-events off
break duckdb::InternalException::InternalException(std::__cxx11::basic_string<char, std::char_traits<char>, std::allocator<char> > const&)
run
bt 18
quit

#pragma once

#include <iosfwd>
#include <string>
#include <string_view>

namespace dbclient::repl::detail {

// Reads a secret without echo, history, completion, or persistent storage.
std::string ReadSecretFromTerminal(std::string_view prompt, std::ostream &output);

} // namespace dbclient::repl::detail

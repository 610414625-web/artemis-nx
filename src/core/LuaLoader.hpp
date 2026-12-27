#pragma once

#include <filesystem>
#include <string>

#include "AstModel.hpp"

namespace artc {

class LuaLoader {
public:
    // Parse a Lua-table `.ast` data chunk in a restricted sandbox.
    // Throws std::runtime_error on syntax, memory, instruction-limit or
    // structural errors.  No os/io/package/debug/load/dofile APIs are exposed.
    AstScript load_ast(const std::filesystem::path& path) const;

    // Non-throwing variant for Switch/GCC-16 compatibility: returns false and
    // populates `error` instead of unwinding C++ exceptions on bad scripts.
    bool load_ast_safe(const std::filesystem::path& path, AstScript& out,
                       std::string* error = nullptr) const;
};

}  // namespace artc

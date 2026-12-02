#pragma once
// Environment variables (the SHADETUBE_* switches of tests and sandboxed runs) as UTF-8; "" when unset or empty.
// Windows reads the process environment block (GetEnvironmentVariableW, which sees SetEnvironmentVariableW; the CRT's
// getenv does not); Linux: getenv.
#include <string>

namespace st {

std::string envVar(const char* name);

} // namespace st

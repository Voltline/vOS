// Precompiled standard C++ header for native clang++ on vOS.
// Usage:
//   clang++ -include-pch /usr/include/c++/v1/vos_std.hpp.pch file.cpp -o prog
//   clang++ -O2 -include-pch /usr/include/c++/v1/vos_std.O2.hpp.pch file.cpp -o prog
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

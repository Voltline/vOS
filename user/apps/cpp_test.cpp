// FILE: user/apps/cpp_test.cpp
// First standard C++20 userland application on vOS RV64
// Exercises libc++, libc++abi, libunwind: iostream, STL, fstream, RTTI, and exception unwinding.

#include <algorithm>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Shape {
    virtual ~Shape() = default;
    virtual std::string name() const = 0;
    virtual int area() const = 0;
};

struct Rect final : Shape {
    int w;
    int h;
    Rect(int width, int height) : w(width), h(height) {}
    std::string name() const override { return "Rect"; }
    int area() const override { return w * h; }
};

struct UnwindGuard {
    bool& destroyed;
    explicit UnwindGuard(bool& flag) : destroyed(flag) {}
    ~UnwindGuard() { destroyed = true; }
};

void throw_with_raii(bool& guard_destroyed) {
    UnwindGuard guard(guard_destroyed);
    throw std::runtime_error("vos-cpp-unwind-ok");
}

} // namespace

int main() {
    std::cout << "[CPP] hello from C++20 libc++ on vOS RV64!\n";

    // 1. STL vector, sort, map, unique_ptr, sstream
    std::vector<int> nums = {40, 10, 30, 20};
    std::sort(nums.begin(), nums.end());

    std::map<std::string, int> scores = {{"vOS", 100}, {"vLang", 95}};
    std::ostringstream oss;
    oss << nums.front() << ".." << nums.back() << " vOS=" << scores["vOS"];
    if (oss.str() != "10..40 vOS=100") {
        std::cerr << "[TEST] cpp: FAIL (stl got='" << oss.str() << "')\n";
        return 1;
    }

    // 2. RTTI (dynamic_cast) & virtual dispatch
    std::unique_ptr<Shape> shape = std::make_unique<Rect>(6, 7);
    auto* rect = dynamic_cast<Rect*>(shape.get());
    if (!rect || shape->name() != "Rect" || shape->area() != 42) {
        std::cerr << "[TEST] cpp: FAIL (rtti)\n";
        return 2;
    }

    // 3. C++ exception handling + libunwind RAII stack unwinding
    bool guard_destroyed = false;
    std::string caught_msg;
    try {
        throw_with_raii(guard_destroyed);
    } catch (const std::exception& e) {
        caught_msg = e.what();
    }
    if (!guard_destroyed || caught_msg != "vos-cpp-unwind-ok") {
        std::cerr << "[TEST] cpp: FAIL (eh destroyed=" << guard_destroyed
                  << " msg='" << caught_msg << "')\n";
        return 3;
    }

    // 4. Standard fstream I/O on /tmp
    const std::string path = "/tmp/cpp_io.txt";
    {
        std::ofstream ofs(path);
        ofs << "vOS+C++20=42";
    }
    std::string file_content;
    {
        std::ifstream ifs(path);
        std::getline(ifs, file_content);
    }
    if (file_content != "vOS+C++20=42") {
        std::cerr << "[TEST] cpp: FAIL (fstream got='" << file_content << "')\n";
        return 4;
    }

    std::cout << "[CPP] stl=(" << oss.str() << ") area=" << shape->area()
              << " eh=" << caught_msg << " fs=" << file_content << "\n";
    std::cout << "[TEST] cpp: PASS\n";
    return 0;
}

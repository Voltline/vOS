// FILE: user/apps/cpp_test.cpp
// First standard C++20 userland application on vOS RV64
// Exercises libc++, libc++abi, libunwind: iostream, STL, fstream, RTTI, and exception unwinding,
// and the same from several threads at once (static initialisation, exceptions).

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>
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

// A function-local static that takes a while to build, so that the other threads arrive while it
// is in progress and must wait on its guard
std::atomic<int> slow_builds{0};
int slow_static() {
    static int value = [] {
        slow_builds.fetch_add(1);
        ::usleep(50000);
        return 42;
    }();
    return value;
}

// Four threads: each enters slow_static() together and then throws and catches 200 exceptions
bool threads_ok() {
    std::atomic<int> sum{0};
    std::atomic<int> caught{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; t++) {
        threads.emplace_back([&sum, &caught, t] {
            sum.fetch_add(slow_static());
            for (int i = 0; i < 200; i++) {
                try {
                    throw std::runtime_error("t" + std::to_string(t));
                } catch (const std::runtime_error& e) {
                    if (e.what()[0] == 't') caught.fetch_add(1);
                }
            }
        });
    }
    for (auto& th : threads) th.join();
    return slow_builds.load() == 1 && sum.load() == 4 * 42 && caught.load() == 800;
}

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

    // 5. Phase 6 stress: 16 MiB heap allocation + vFS v2 double-indirect (>4.1 MiB) sparse/write check
    {
        constexpr size_t kMemBytes = 16 * 1024 * 1024;
        std::vector<uint8_t> big_mem(kMemBytes, 0xA5);
        big_mem.front() = 0x11;
        big_mem.back() = 0x99;
        if (big_mem[0] != 0x11 || big_mem[kMemBytes / 2] != 0xA5 || big_mem.back() != 0x99) {
            std::cerr << "[TEST] cpp: FAIL (16MiB alloc)\n";
            return 5;
        }
    }

    {
        // Offset 4.5 MiB sits well inside the vFS v2 double-indirect block range (> 4.04 MiB)
        const std::string big_path = "/home/big_v2.bin";
        constexpr size_t kDindOff = 4600 * 1024;
        const std::string tag = "vFS-v2-double-indirect-OK";
        {
            std::ofstream ofs(big_path, std::ios::binary | std::ios::trunc);
            ofs.seekp(static_cast<std::streamoff>(kDindOff));
            ofs.write(tag.data(), static_cast<std::streamsize>(tag.size()));
            if (!ofs) {
                std::cerr << "[TEST] cpp: FAIL (vFS v2 big write)\n";
                return 6;
            }
        }
        std::string read_back(tag.size(), '\0');
        {
            std::ifstream ifs(big_path, std::ios::binary);
            ifs.seekg(static_cast<std::streamoff>(kDindOff));
            ifs.read(read_back.data(), static_cast<std::streamsize>(read_back.size()));
        }
        ::unlink(big_path.c_str());
        if (read_back != tag) {
            std::cerr << "[TEST] cpp: FAIL (vFS v2 dind got='" << read_back << "')\n";
            return 7;
        }
    }

    if (!threads_ok()) {
        std::cerr << "[TEST] cpp: FAIL (threads: builds=" << slow_builds.load() << ")\n";
        return 8;
    }

    std::cout << "[CPP] stl=(" << oss.str() << ") area=" << shape->area()
              << " eh=" << caught_msg << " fs=" << file_content << " dind=OK threads=OK\n";
    std::cout << "[TEST] cpp: PASS\n";
    return 0;
}

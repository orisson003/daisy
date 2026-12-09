// A C++ program built for glibc and libstdc++ (Debian's) and run through ld.so lifted with libc, libm, libstdc++ and
// libgcc_s (docs/LINUX.md 2a): iostream, std::string, std::vector, std::thread with join, a thrown and caught
// exception (libgcc_s unwinds through the program's own frames and lands in its handler), and a destructor run by the
// unwinder on the way. BAD on a wrong value; last line "done", status 42.
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#include <atomic>

static int destroyed;
struct Guard { int id; ~Guard() { destroyed += id; } };

static int thrower(int n) {
    Guard g{n};
    if (n > 2) throw std::runtime_error("deep " + std::to_string(n));
    return thrower(n + 1) + 1;
}

int main(int argc, char **argv) {
    std::cout << "argc " << argc << ", " << (argc > 1 ? argv[1] : "-") << std::endl;
    std::vector<std::string> v;
    for (int k = 0; k < 5; k++) v.push_back("item" + std::to_string(k * k));
    std::string all;
    for (auto &s : v) all += s + ",";
    std::cout << all << " " << 3.25 << " " << std::hex << 255 << std::dec << std::endl;
    if (all != "item0,item1,item4,item9,item16,") std::cout << "BAD strings " << all << std::endl;

    std::atomic<long> sum{0};
    std::vector<std::thread> ts;
    for (int k = 1; k <= 3; k++) ts.emplace_back([&sum, k] { for (int n = 0; n < 10000; n++) sum += k; });
    for (auto &t : ts) t.join();
    if (sum != 60000) std::cout << "BAD thread sum " << sum << std::endl;
    std::cout << "threads ok, sum " << sum << std::endl;

    try {
        thrower(0);
        std::cout << "BAD no exception" << std::endl;
    } catch (const std::runtime_error &e) {
        std::cout << "caught: " << e.what() << std::endl;
        if (std::string(e.what()) != "deep 3") std::cout << "BAD message" << std::endl;
    }
    if (destroyed != 0 + 1 + 2 + 3) std::cout << "BAD destructors " << destroyed << std::endl;
    std::cout << "destructors ok, " << destroyed << std::endl;
    std::cout << "done" << std::endl;
    return 42;
}

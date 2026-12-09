// tests/mac64 cx2 (batch 5): the C++ conversions batch 4 left open. The library calls the program's override of a
// virtual function that returns a class through memory (error_category::message, via system_error::what); long
// double through the library both ways (to_string, a stream, stold); a type's name from typeid reads std::__1; the
// program's own operator new and delete, which the library's allocations must use too
#include <cstdio>
#include <cstdlib>
#include <new>
#include <sstream>
#include <string>
#include <system_error>
#include <typeinfo>
#include <vector>
static long news, deletes;
void *operator new(std::size_t n) { news++; void *p = std::malloc(n ? n : 1); if (!p) throw std::bad_alloc(); return p; }
void operator delete(void *p) noexcept { if (p) deletes++; std::free(p); }
void operator delete(void *p, std::size_t) noexcept { if (p) deletes++; std::free(p); }
struct MyCategory : std::error_category {
    const char *name() const noexcept override { return "mine"; }
    std::string message(int ev) const override { return "my error number " + std::to_string(ev) + " with a message long enough to be a long string"; }
};
int main() {
    static MyCategory cat;
    std::system_error e(std::error_code(5, cat), "while testing");
    std::printf("what: %s\n", e.what());
    std::printf("message: %s\n", std::error_code(7, cat).message().c_str());
    long double x = 2.75L;
    std::printf("to_string: %s\n", std::to_string(x).c_str());
    std::ostringstream os; os.precision(4); os << x * 2; std::printf("stream: %s\n", os.str().c_str());
    std::printf("stold: %.3Lf\n", std::stold("12.625"));
    std::printf("typeid: %s %s\n", typeid(std::string).name(), typeid(std::vector<int>).name());
    long n0 = news, d0 = deletes;
    { std::string big(100, 'z'); std::ostringstream o2; o2 << big << big; std::string r = o2.str(); std::printf("len %zu\n", r.size()); }
    std::printf("the program's new/delete took the library's allocations: %d\n", news > n0 && deletes > d0);
    return 0;
}

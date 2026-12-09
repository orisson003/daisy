// tests/mac64 abi_test's C++ half (batch 4): a C++ exception the Mac throws, the type_info a program's catch of
// std::exception names, and what() of the object a catch sees
#include <stdexcept>
#include <typeinfo>
extern "C" void m64t_throw_range(void) { throw std::out_of_range("index 9 of 3"); }
extern "C" const void *m64t_ti_exception(void) { return &typeid(std::exception); }
extern "C" const void *m64t_ti_runtime(void) { return &typeid(std::runtime_error); }
extern "C" const char *m64t_what(void *obj) { return static_cast<std::exception *>(obj)->what(); }
// batch 5: a class that is not trivially copyable (returned through x8 on arm64 whatever its size), returned by a
// function pointer the test points at a typed entry of the program
struct NT { long v; NT() : v(0) {} NT(const NT &o) : v(o.v) {} ~NT() {} };
extern "C" long m64t_call_nt(void *fp, long k) { NT r = reinterpret_cast<NT (*)(long)>(fp)(k); return r.v; }

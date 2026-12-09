// tests/mac64 cx1 (batch 4): a C++ program on libc++: strings short and long (the layout its own code and the
// library must agree on), std::to_string (returned in memory), streams, containers, algorithms with lambdas,
// std::function, shared_ptr, exceptions the library throws caught by base class, the program's own exception classes,
// typeid and dynamic_cast, std::thread
#include <algorithm>
#include <cstdio>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <typeinfo>
#include <unordered_map>
#include <vector>
struct Shape { virtual ~Shape() {} virtual double area() const = 0; virtual std::string name() const { return "shape"; } };
struct Sq : Shape { double s; explicit Sq(double s) : s(s) {} double area() const override { return s * s; } std::string name() const override { return "square of side " + std::to_string((int)s); } };
struct Circle : Shape { double r; explicit Circle(double r) : r(r) {} double area() const override { return 3.0 * r * r; } };
struct MyError : std::runtime_error { int code; MyError(const std::string &m, int c) : std::runtime_error(m), code(c) {} };
static void fail_deep(int n) { if (!n) throw MyError("deep failure", 42); fail_deep(n - 1); }
int main() {
    std::string s = "short", l(40, 'x');
    l += " and more text past the short-string limit";
    std::printf("sizes %zu %zu, %s\n", s.size(), l.size(), (s + "|" + l.substr(0, 10)).c_str());
    std::printf("to_string %s %s %s\n", std::to_string(12345).c_str(), std::to_string(-7L).c_str(), std::to_string(2.5).c_str());
    std::ostringstream os; os << "int " << 42 << " double " << 3.25 << " str " << s; std::printf("%s\n", os.str().c_str());
    std::istringstream is("10 20 30"); int a, b, c; is >> a >> b >> c; std::printf("parsed %d\n", a + b + c);
    std::vector<std::string> v = {"pear", "apple", "fig", "banana with a long name that is not short"};
    std::sort(v.begin(), v.end(), [](const std::string &x, const std::string &y) { return x.size() < y.size(); });
    for (auto &x : v) std::printf("%s;", x.c_str()); std::printf("\n");
    std::map<std::string, int> m; for (auto &x : v) m[x] = (int)x.size();
    std::unordered_map<int, std::string> u; u[1] = "one"; u[2] = "two"; u[1000] = std::string(30, 'k');
    std::printf("map %zu first %s, umap %s %zu\n", m.size(), m.begin()->first.c_str(), u[2].c_str(), u[1000].size());
    std::function<int(int)> f = [k = 3](int x) { return x * k; }; std::printf("function %d\n", f(14));
    std::vector<std::shared_ptr<Shape>> shapes = {std::make_shared<Sq>(3), std::make_shared<Circle>(2)};
    for (auto &p : shapes) { const Shape &r = *p; std::printf("%s area %.1f type %s sq %d\n", r.name().c_str(), r.area(), typeid(r).name(), dynamic_cast<const Sq *>(&r) != nullptr); }
    try { std::vector<int> w(3); (void)w.at(9); } catch (const std::exception &e) { std::printf("caught std::exception: %s\n", e.what()); }
    try { (void)std::stoi("not a number"); } catch (const std::invalid_argument &e) { std::printf("caught invalid_argument\n"); }
    try { fail_deep(5); } catch (const std::runtime_error &e) { std::printf("caught %s code %d\n", e.what(), dynamic_cast<const MyError &>(e).code); }
    int sum = 0; std::thread t([&] { for (int i = 1; i <= 100; i++) sum += i; }); t.join(); std::printf("thread %d\n", sum);
    std::cout << "cout " << s << ' ' << 7 << std::endl;
    return 0;
}

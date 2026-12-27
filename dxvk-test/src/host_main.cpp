#include <cstdio>
#include <string>
std::string run_triangle(void *window, unsigned w, unsigned h, int frames);
int main() {
    int fake_window;
    std::string r = run_triangle(&fake_window, 640, 480, 5);
    fputs(r.c_str(), stdout);
    return r.find("RESULT: PASS") == std::string::npos;
}

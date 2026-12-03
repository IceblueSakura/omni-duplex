#include <omni/runtime.hpp>

int main() {
    omni::Runtime runtime(omni::Config{});
    return runtime.apply(omni::events::InitSystem{}).applied() ? 0 : 1;
}

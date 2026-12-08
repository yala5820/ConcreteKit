#include <concrete/runtime/runtime_info.hpp>

#include <iostream>

int main() {
    std::cout << "ConcreteKit " << concrete::runtime_version() << '\n';
}

#include <iostream>

#include "version.hpp"

int main() {
    std::cout << "silo " << silo::version() << '\n';
    return 0;
}

#include "inventory.hpp"

#include <iostream>

int main(int argc, char* argv[]) {
    if (argc != 4) {
        std::cerr << "Usage: inventory CONFIG.json EVENTS.csv REPORT.json\n";
        return 2;
    }
    return inventory::run(argv[1], argv[2], argv[3], std::cerr);
}
    
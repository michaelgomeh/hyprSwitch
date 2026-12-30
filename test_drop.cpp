#include "drop.hpp"

#include <cassert>
#include <cstdio>

using namespace HyprSwitch;

int main() {
    // card from x=100, 200 wide: the outer 22% on each side mean "between windows", the middle means "onto this one"
    assert(zoneAt(101, 100, 200) == EZone::Before);
    assert(zoneAt(143, 100, 200) == EZone::Before);
    assert(zoneAt(145, 100, 200) == EZone::Onto);
    assert(zoneAt(255, 100, 200) == EZone::Onto);
    assert(zoneAt(257, 100, 200) == EZone::After);
    assert(zoneAt(50, 100, 200) == EZone::Before); // left of the card
    assert(zoneAt(400, 100, 200) == EZone::After); // right of it

    // a window alone in column 1 of [0 1 2]: gaps 1 and 2 touch it, so nothing moves
    assert(!insertIndex(1, 1, 1));
    assert(!insertIndex(1, 1, 2));
    assert(insertIndex(1, 1, 0) == 0u);
    assert(insertIndex(1, 1, 3) == 2u); // its own column goes away first, so the index shifts down
    assert(insertIndex(0, 1, 2) == 1u);

    // a window taken out of a stack in column 1: the column stays, every gap makes a new one
    assert(insertIndex(1, 2, 1) == 1u);
    assert(insertIndex(1, 2, 2) == 2u);
    assert(insertIndex(1, 2, 3) == 3u);

    std::puts("drop: all tests passed");
}

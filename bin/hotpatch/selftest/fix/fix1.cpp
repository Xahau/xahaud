#include <cstdio>
#include <stdexcept>
#include <string>
#include "toy.h"
static int counter = 5;           // blob .data
static int zeroed[16];            // blob .bss
static const char* const names[] = {"alpha", "beta"};   // absolute pointers -> fixups
int txValue(int x) { zeroed[0]++; return x + 2 + (counter - 5) + (names[1][0] == 'b' ? 0 : 1000) + protoValue(0) - 0x55; }
int txMayThrow(int x)
{
    if (x < 0) throw std::runtime_error(std::string("patched ") + names[0]);
    char buf[32]; std::snprintf(buf, sizeof buf, "%d", x);   // libc through the image's PLT
    return x + (buf[0] ? 1 : 0);
}
int txBlocking(int x) { return x + 200; }

#include "toy.h"
int rpcValue(int x) { return x + 2000; }
int txValue(int x) { return x + 3; }
unsigned txLoop(unsigned char const* p, unsigned n) { unsigned s = 1000000; while (n--) s += *p++; return s; }

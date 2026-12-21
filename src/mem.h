#pragma once
// How much memory this pc has to spare, for everything that keeps a cache or picks a size by it.
#include <cstdint>

namespace mem {

enum Level { Roomy, Tight, Small }; // in order: compare with >=

Level Now(); // the pc's own size, or Small while memory runs out. any thread
uint64_t Avail(); // free physical memory right now, bytes; 0 if windows won't say. any thread
bool Look(); // looks again: true once as memory starts running out, then false until it has been fine for a while. ui thread only

}

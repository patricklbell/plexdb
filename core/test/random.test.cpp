module;
#include <cstdlib>

module plexdb.test.random;

import plexdb.base;

using namespace plexdb;

SimRng rng_of(U64 seed) {
    // splitmix64, which never leaves xorshift's stuck state of 0 for a seed in use
    U64 z = seed + 0x9E3779B97F4A7C15;
    z     = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9;
    z     = (z ^ (z >> 27)) * 0x94D049BB133111EB;
    return SimRng{.state = (z ^ (z >> 31)) | 1};
}

U64 next(SimRng& rng) {
    rng.state ^= rng.state << 13;
    rng.state ^= rng.state >> 7;
    rng.state ^= rng.state << 17;
    return rng.state;
}

U64 below(SimRng& rng, U64 n) {
    return next(rng) % n;
}

U64 between(SimRng& rng, Rng1U64 range) {
    return range.start + below(rng, range.end - range.start + 1);
}

bool one_in(SimRng& rng, U64 n) {
    return below(rng, n) == 0;
}

static U64 from_environment(const char* name, U64 otherwise) {
    const char* text = std::getenv(name);
    return text ? std::strtoull(text, nullptr, 10) : otherwise;
}

Seeds seeds_to_run(U64 count) {
    U64 seed = from_environment("PLEXDB_TEST_SEED", 0);
    if (seed != 0) {
        return {.first = seed, .count = 1};
    }
    return {.first = 1, .count = count * from_environment("PLEXDB_TEST_SCALE", 1)};
}

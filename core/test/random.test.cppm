export module plexdb.test.random;

import plexdb.base;

using namespace plexdb;

export {
    struct SimRng {
        U64 state = 0x9E3779B97F4A7C15;
    };

    // streams of nearby seeds are unrelated
    SimRng rng_of(U64 seed);
    U64    next(SimRng & rng);
    U64    below(SimRng & rng, U64 n);
    U64    between(SimRng & rng, Rng1U64 range); // either end included
    bool   one_in(SimRng & rng, U64 n);

    struct Seeds {
        U64 first;
        U64 count;
    };

    // The seeds a randomized test runs: 1 to `count`, unless the environment sets others.
    //   PLEXDB_TEST_SEED=17    only seed 17, to reproduce a failure
    //   PLEXDB_TEST_SCALE=100  a hundred times as many, to search for longer
    Seeds seeds_to_run(U64 count);
}

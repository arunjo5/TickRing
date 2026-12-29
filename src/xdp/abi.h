#pragma once

#include "feed/frame.h"

// Shared C ABI between the XDP object and its loader. Only the selected
// hardware queue can redirect into this socket.
struct feed_config {
    struct feed_endpoint target;
    unsigned int queue;
    unsigned int timed;
    unsigned int pass;
};

struct feed_counters {
    unsigned long long matched;
    unsigned long long other_queue;
    unsigned long long collisions;
    unsigned long long redirect_errors;
    unsigned long long last_other_queue;
};

// Indexed by the low bits of the first Mold message sequence. An occupied
// slot must never be overwritten, even if the consumer falls far behind.
#define FEED_STAMPS (1u << 18)
struct feed_stamp {
    unsigned long long sequence;
    unsigned long long ns;
};

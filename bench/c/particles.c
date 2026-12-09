#include "support.h"

typedef struct {
    long x;
    long y;
} Vec2;

typedef struct {
    Vec2 position;
    Vec2 velocity;
} Particle;

static Vec2 add(Vec2 a, Vec2 b) {
    return (Vec2){a.x + b.x, a.y + b.y};
}

static Particle step(Particle p) {
    p.position = add(p.position, p.velocity);
    if (p.position.x < 0 || p.position.x > 1000) {
        p.velocity.x = 0 - p.velocity.x;
    }
    if (p.position.y < 0 || p.position.y > 1000) {
        p.velocity.y = 0 - p.velocity.y;
    }
    return p;
}

int main(void) {
    long checksum = 0;
    for (long k = 0; k < 2000; k += 1) {
        Particle p = {{k % 1000, (k * 7) % 1000}, {k % 13 - 6, k % 7 - 3}};
        for (long t = 0; t < 40000; t += 1) {
            p = step(p);
        }
        checksum += p.position.x * 3 + p.position.y;
    }
    print_i64(checksum);
    return 0;
}

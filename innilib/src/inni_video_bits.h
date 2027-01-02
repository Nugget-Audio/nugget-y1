/***************************************************************************
 * InniLib - Small MSB-first bit reader for video headers
 ****************************************************************************/
#ifndef INNI_VIDEO_BITS_H
#define INNI_VIDEO_BITS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct inni_bits {
    const uint8_t *data;
    size_t size;      /* bytes */
    size_t bitpos;
    bool error;
};

static inline void inni_bits_init(struct inni_bits *b, const uint8_t *data, size_t size)
{
    b->data = data;
    b->size = size;
    b->bitpos = 0;
    b->error = (data == NULL && size != 0);
}

static inline uint32_t inni_bits_get(struct inni_bits *b, unsigned n)
{
    if (n == 0)
        return 0;
    if (n > 32 || b->error || b->bitpos + n > b->size * 8) {
        b->error = true;
        return 0;
    }
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++) {
        size_t p = b->bitpos++;
        v = (v << 1) | (uint32_t)((b->data[p >> 3] >> (7 - (p & 7))) & 1);
    }
    return v;
}

static inline bool inni_bits_flag(struct inni_bits *b)
{
    return inni_bits_get(b, 1) != 0;
}

static inline uint32_t inni_bits_ue(struct inni_bits *b)
{
    unsigned zeros = 0;
    while (!b->error && inni_bits_get(b, 1) == 0) {
        zeros++;
        if (zeros >= 32) {
            b->error = true;
            return 0;
        }
    }
    if (b->error)
        return 0;
    if (zeros == 0)
        return 0;
    uint32_t suffix = inni_bits_get(b, zeros);
    if (b->error)
        return 0;
    return ((1u << zeros) - 1u) + suffix;
}

static inline int32_t inni_bits_se(struct inni_bits *b)
{
    uint32_t k = inni_bits_ue(b);
    if (k & 1u)
        return (int32_t)((k + 1u) >> 1);
    return -(int32_t)(k >> 1);
}

/* True when at least one syntax bit remains before the RBSP stop bit. */
static inline bool inni_bits_more_rbsp(const struct inni_bits *b)
{
    if (b->error || b->bitpos >= b->size * 8)
        return false;
    size_t last = b->size;
    while (last > 0 && b->data[last - 1] == 0)
        last--;
    if (last == 0)
        return false;
    uint8_t v = b->data[last - 1];
    int ctz = 0;
    while ((v & 1u) == 0) {
        v >>= 1;
        ctz++;
    }
    size_t stop = (last - 1) * 8 + (size_t)(7 - ctz);
    return b->bitpos < stop;
}

#endif /* INNI_VIDEO_BITS_H */

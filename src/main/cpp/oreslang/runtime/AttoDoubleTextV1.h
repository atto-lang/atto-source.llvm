#ifndef ATTO_DOUBLE_TEXT_V1_H
#define ATTO_DOUBLE_TEXT_V1_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
/* The text of a double: the fewest digits that read back as the same number,
 * always with a decimal point. From 1.0e-4 up to, but not including, 1.0e16 it
 * has no exponent. Infinity, -Infinity and NaN are spelled out.
 *
 * Only the digits and the exponent are taken from libc, so a locale that the
 * host program set cannot change the bytes. */
enum { ATTO_DOUBLE_TEXT_MAX = 32 };

/* Whether `digits` with the point after the first one reads back as `number`. */
static inline int atto_double_digits_hold(const char *digits, int count, int exponent, double number) {
    char text[40];
    memcpy(text, digits, (size_t)count);
    snprintf(text + count, sizeof text - (size_t)count, "e%d", exponent - (count - 1));
    return strtod(text, NULL) == number;
}
/* The digits of a positive finite number, without trailing zeros. */
static inline int atto_double_digits(double number, char digits[18], int *exponent) {
    /* Every normal number keeps its 15 leading digits, so a shorter form is
     * found by dropping zeros. A subnormal number has fewer. */
    for (int precision = number < 2.2250738585072014e-308 ? 1 : 15;; ++precision) {
        char text[40];
        snprintf(text, sizeof text, "%.*e", precision - 1, number);
        int count = 0;
        const char *at = text;
        for (; *at != 'e'; ++at)
            if (*at >= '0' && *at <= '9') digits[count++] = *at;
        *exponent = atoi(at + 1);
        int found = precision >= 17 || atto_double_digits_hold(digits, count, *exponent, number);
        /* Below a power of two the gap is half as wide as above it, so the
         * nearest candidate can miss while the next one up reads back. */
        if (!found) {
            char above[18];
            int last = count - 1;
            memcpy(above, digits, (size_t)count);
            while (last > 0 && above[last] == '9') above[last--] = '0';
            if (above[last] != '9') {
                above[last]++;
                if (atto_double_digits_hold(above, count, *exponent, number)) {
                    memcpy(digits, above, (size_t)count);
                    found = 1;
                }
            }
        }
        if (!found) continue;
        while (count > 1 && digits[count - 1] == '0') --count;
        return count;
    }
}
/* Writes at most ATTO_DOUBLE_TEXT_MAX bytes and returns how many. */
static inline size_t atto_double_text(uint64_t bits, char *out) {
    double number;
    memcpy(&number, &bits, sizeof number);
    size_t at = 0;
    if (number != number) { memcpy(out, "NaN", 3); return 3; }
    if (bits >> 63) { out[at++] = '-'; number = -number; }
    if (number > 1.7976931348623157e308) { memcpy(out + at, "Infinity", 8); return at + 8; }
    if (number == 0) { memcpy(out + at, "0.0", 3); return at + 3; }
    char digits[18];
    int exponent;
    const int count = atto_double_digits(number, digits, &exponent);
    if (exponent < -4 || exponent >= 16) {
        out[at++] = digits[0];
        out[at++] = '.';
        if (count == 1) out[at++] = '0';
        memcpy(out + at, digits + 1, (size_t)(count - 1));
        at += (size_t)(count - 1);
        return at + (size_t)snprintf(out + at, 8, "e%d", exponent);
    }
    if (exponent < 0) {
        out[at++] = '0';
        out[at++] = '.';
        for (int zero = -1; zero > exponent; --zero) out[at++] = '0';
        memcpy(out + at, digits, (size_t)count);
        return at + (size_t)count;
    }
    for (int place = 0; place <= exponent; ++place) out[at++] = place < count ? digits[place] : '0';
    out[at++] = '.';
    if (count <= exponent + 1) { out[at++] = '0'; return at; }
    memcpy(out + at, digits + exponent + 1, (size_t)(count - exponent - 1));
    return at + (size_t)(count - exponent - 1);
}
#endif

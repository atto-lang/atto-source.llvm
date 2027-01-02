/* The text of a double: the fewest digits that read back as the same number,
 * always with a decimal point. */
#include "oreslang/runtime/AttoDoubleTextV1.h"
#include "oreslang/runtime/NativeStringRegion.h"
#include <locale.h>

static int failures;
static void check(double number, const char *expected) {
    char text[ATTO_DOUBLE_TEXT_MAX];
    uint64_t bits;
    memcpy(&bits, &number, sizeof bits);
    const size_t size = atto_double_text(bits, text);
    if (size != strlen(expected) || memcmp(text, expected, size)) {
        fprintf(stderr, "expected %s, found %.*s\n", expected, (int)size, text);
        ++failures;
    }
}
static void known(void) {
    check(2.0, "2.0"); check(-2.5, "-2.5"); check(0.1, "0.1"); check(0.1 + 0.2, "0.30000000000000004");
    check(0.0, "0.0"); check(-0.0, "-0.0"); check(100.0, "100.0"); check(1234.5678, "1234.5678");
    check(1.0 / 3.0, "0.3333333333333333"); check(2.0 / 3.0, "0.6666666666666666");
    check(0.0001, "0.0001"); check(0.00001, "1.0e-5"); check(1.25e-7, "1.25e-7");
    check(9999999999999998.0, "9999999999999998.0"); check(1e16, "1.0e16"); check(1.5e300, "1.5e300");
    check(9007199254740993.0, "9007199254740992.0");
    /* The ends of the range, and two powers of two with an uneven gap. */
    check(1.7976931348623157e308, "1.7976931348623157e308"); check(2.2250738585072014e-308, "2.2250738585072014e-308");
    check(5e-324, "5.0e-324"); check(9.5367431640625e-07, "9.5367431640625e-7");
    check(1.0 / 0.0, "Infinity"); check(-1.0 / 0.0, "-Infinity"); check(0.0 / 0.0, "NaN"); check(-(0.0 / 0.0), "NaN");
}
/* No number may take more room than the buffer, and every one reads back. */
static void random_numbers(void) {
    uint64_t seed = 0x9e3779b97f4a7c15u;
    for (int round = 0; round < 50000; ++round) {
        seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17;
        double number, back;
        memcpy(&number, &seed, sizeof number);
        char text[ATTO_DOUBLE_TEXT_MAX + 1];
        const size_t size = atto_double_text(seed, text);
        if (size > ATTO_DOUBLE_TEXT_MAX) { ++failures; return; }
        text[size] = 0;
        back = strtod(text, NULL);
        if (number == number && (back != number || !strchr(text, '.')) && !strstr(text, "Infinity")) ++failures;
    }
}
int main(void) {
    known();
    random_numbers();
    /* A host program may use a locale that writes a comma. */
    if (setlocale(LC_ALL, "de_DE.UTF-8") || setlocale(LC_ALL, "fr_FR.UTF-8")) known();
    setlocale(LC_ALL, "C");
    const double number = 2.5;
    int64_t bits;
    memcpy(&bits, &number, sizeof bits);
    if (ores_string_region_begin(0) != 0) return 1;
    if (!ores_string_equal(atto_string_from_double(bits), ores_string_literal("2.5", 3))) ++failures;
    if (ores_string_region_end() != 0) ++failures;
    if (!failures) puts("ATTO_DOUBLE_TEXT_PASS");
    return failures != 0;
}

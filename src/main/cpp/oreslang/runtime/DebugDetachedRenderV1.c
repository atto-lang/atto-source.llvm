#include "DebugDetachedRenderV1.h"
#include <string.h>

static bool path_ok(const char *s, size_t n) {
    size_t start = 0;
    for (size_t i = 0; i <= n; ++i) {
        if (i == n || s[i] == '/') {
            size_t len = i - start;
            if (!len || (len == 1 && s[start] == '.') ||
                (len == 2 && s[start] == '.' && s[start+1] == '.')) return false;
            start = i + 1;
        } else {
            unsigned char c = (unsigned char)s[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.')) return false;
        }
    }
    return true;
}
/* Decimal conversion without signed overflow, implementation-defined casts,
 * locale or a format library. Negative magnitude is unsigned subtraction. */
static size_t decimal(char out[20], uint64_t value) {
    size_t n = 0;
    do { out[n++] = (char)('0' + value % 10u); value /= 10u; } while (value);
    for (size_t i = 0; i < n / 2; ++i) {
        char c = out[i]; out[i] = out[n-1-i]; out[n-1-i] = c;
    }
    return n;
}
static void append(char **cursor, const char *s, size_t n) {
    memcpy(*cursor, s, n); *cursor += n;
}
bool atto_dbg_render_detached(const AttoDbgDetached *d, char *out,
                              size_t capacity, size_t *length) {
    if (!d || !out || !length || !d->image_epoch || d->record.site >= ATTO_DBG_IMAGE_SITES ||
        !d->site.line || !d->site.column || d->site.kind != d->record.kind) return false;
    const char *pe = memchr(d->site.path, 0, sizeof d->site.path);
    const char *ee = memchr(d->site.expression, 0, sizeof d->site.expression);
    if (!pe || !ee) return false;
    size_t pn = (size_t)(pe - d->site.path), en = (size_t)(ee - d->site.expression);
    if (!path_ok(d->site.path, pn)) return false;
    size_t escaped = en;
    for (size_t i = 0; i < en; ++i) {
        unsigned char c = (unsigned char)d->site.expression[i];
        if (c < 32 || c > 126) return false;
        if (c == '\\') ++escaped;
    }
    char line[20], col[20], digits[20];
    size_t ln = decimal(line, d->site.line), cn = decimal(col, d->site.column), vn = 0;
    bool neg = false;
    const char *value = digits;
    switch (d->record.kind) {
        case ATTO_DBG_INT:
            if (!en) return false;
            neg = (d->record.bits >> 63) != 0;
            vn = decimal(digits, neg ? UINT64_C(0) - d->record.bits : d->record.bits);
            break;
        case ATTO_DBG_BOOL:
            if (!en || d->record.bits > 1) return false;
            value = d->record.bits ? "true" : "false";
            vn = d->record.bits ? 4 : 5;
            break;
        case ATTO_DBG_LOCATION:
            if (en || d->record.bits) return false;
            break;
        default: return false;
    }
    size_t needed = 5 + pn + ln + cn;
    if (en) needed += 4 + escaped + vn + (neg ? 1u : 0u);
    if (needed > ATTO_DBG_RENDER_LIMIT || needed > capacity) return false;
    char *p = out;
    *p++ = '['; append(&p, d->site.path, pn); *p++ = ':'; append(&p, line, ln);
    *p++ = ':'; append(&p, col, cn); *p++ = ']';
    if (en) {
        *p++ = ' ';
        for (size_t i = 0; i < en; ++i) {
            char c = d->site.expression[i];
            if (c == '\\') *p++ = '\\';
            *p++ = c;
        }
        append(&p, " = ", 3);
        if (neg) *p++ = '-';
        append(&p, value, vn);
    }
    *p++ = '\n';
    *length = (size_t)(p - out);
    return true;
}

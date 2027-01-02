/* A host that knows an actor only from its generated `.attoabi`.
 *
 *   atto_actor_interface_v1_test <module> <file.attoabi>
 *
 * Finds the symbols the file names in the loaded module, and requires every
 * value in the file to equal the exported word: descriptor, field table, traits
 * and migration headers. The file is read one record per line, as it is written. */
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "ATTO_ACTOR_INTERFACE_FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

/* The runtime an image imports. Nothing here runs image code. */
#define STUB(name) void name(void); void name(void) { abort(); }
STUB(ores_actor_i64_heap_field_try_init) STUB(ores_actor_i64_heap_field_try_read)
STUB(ores_actor_i64_heap_field_try_write) STUB(oreslang_source_actor_frame_push)
STUB(oreslang_source_actor_frame_store_i64) STUB(oreslang_source_actor_frame_load_i64)
STUB(oreslang_source_actor_frame_pop) STUB(oreslang_source_actor_panic)

struct migration { uint64_t reverse, count; const uint64_t* fields; void* run; };
struct migrations { uint64_t count; const struct migration* entries; };

static uint64_t fnv1a64(const char* s, size_t n) {
    uint64_t h = 0xcbf29ce484222325u;
    while (n--) { h ^= (unsigned char)*s++; h *= 0x100000001b3u; }
    return h;
}
static const void* symbol(void* module, const char* name) {
    const void* at = dlsym(module, name);
    if (!at) fprintf(stderr, "missing %s\n", name);
    CHECK(at);
    return at;
}

int main(int argc, char** argv) {
    CHECK(argc == 3);
    void* module = dlopen(argv[1], RTLD_LAZY | RTLD_LOCAL);
    if (!module) fprintf(stderr, "%s\n", dlerror());
    CHECK(module);
    FILE* file = fopen(argv[2], "r");
    CHECK(file);

    char line[4096], actor[256], absent[512];
    CHECK(fgets(line, sizeof line, file));
    CHECK(sscanf(line, "{\"profile\":\"atto-actor-image-int-v1\",\"actor\":\"%255[A-Za-z0-9_]\"", actor) == 1);
    CHECK(strstr(line, "\"abi\":\"cdecl\",\"flags\":0,"));

    uint64_t state, protocol, control;
    CHECK(fgets(line, sizeof line, file));
    CHECK(sscanf(line, "\"state_schema_id\":\"%16" SCNx64 "\",\"protocol_id\":\"%16" SCNx64
                       "\",\"control_id\":\"%16" SCNx64, &state, &protocol, &control) == 3);

    char abi[256], fields[256], init[256], message[256], table[256] = "";
    CHECK(fgets(line, sizeof line, file));
    const int with = sscanf(line, "\"symbols\":{\"descriptor\":\"%255[^\"]\",\"fields\":\"%255[^\"]\","
        "\"migrations\":\"%255[^\"]\",\"init\":\"%255[^\"]\",\"on_message\":\"%255[^\"]\"",
        abi, fields, table, init, message);
    if (with != 5) {
        table[0] = 0;
        CHECK(sscanf(line, "\"symbols\":{\"descriptor\":\"%255[^\"]\",\"fields\":\"%255[^\"]\","
            "\"migrations\":null,\"init\":\"%255[^\"]\",\"on_message\":\"%255[^\"]\"",
            abi, fields, init, message) == 4);
    }
    symbol(module, init);
    symbol(module, message);

    const uint64_t* word = symbol(module, abi);
    CHECK(word[0] == 0x3154434F4F545441u && word[1] == 1);
    CHECK(word[3] == state && word[4] == protocol && word[5] == 0 && word[6] == control);

    const uint64_t* at = symbol(module, fields);
    const uint64_t field_count = *at++;
    CHECK(word[2] == field_count && word[7] == field_count);
    uint64_t seen_fields = 0, seen_blocks = 0;
    const struct migrations* list = table[0] ? symbol(module, table) : NULL;
    snprintf(absent, sizeof absent, "atto_actor_%s_migrations_v1", actor);
    CHECK(list || !dlsym(module, absent));

    char replies[8];
    CHECK(fgets(line, sizeof line, file));
    CHECK(sscanf(line, "\"message_type\":\"int64\",\"result_type\":\"int64\",\"replies\":%7[a-z],", replies) == 1);
    snprintf(absent, sizeof absent, "atto_actor_%s_traits_v1", actor);
    const uint64_t* traits = symbol(module, absent);
    CHECK(traits[0] == 16 && traits[1] == (strcmp(replies, "true") == 0));

    while (fgets(line, sizeof line, file)) {
        char name[256], is_mutable[8], value[32], direction[16];
        uint64_t id;
        if (sscanf(line, "{\"name\":\"%255[^\"]\",\"name_id\":\"%16" SCNx64 "\",\"type\":\"int64\","
                         "\"mutable\":%7[a-z],\"upgrade_value\":%31[^}]", name, &id, is_mutable, value) == 4) {
            CHECK(seen_fields < field_count);
            CHECK(id == fnv1a64(name, strlen(name)) && at[0] == id && at[1] == 0);
            CHECK(at[2] == (strcmp(is_mutable, "true") == 0));
            const int constant = strcmp(value, "null") != 0;
            CHECK(at[3] == (uint64_t)constant);
            CHECK((int64_t)at[4] == (constant ? strtoll(value, NULL, 10) : 0));
            at += 5;
            ++seen_fields;
        } else if (sscanf(line, "{\"direction\":\"%15[a-z]\",\"fields\":[", direction) == 1) {
            CHECK(list && seen_blocks < list->count);
            const struct migration* block = &list->entries[seen_blocks++];
            CHECK(block->reverse == (strcmp(direction, "downgrade") == 0));
            const char* from = strchr(line, '[');
            uint64_t count = 0;
            while ((from = strchr(from, '"')) != NULL) {
                const char* end = strchr(++from, '"');
                CHECK(end && count < block->count);
                CHECK(block->fields[2 * count] == fnv1a64(from, (size_t)(end - from)));
                CHECK(block->fields[2 * count + 1] == 0);
                ++count;
                from = end + 1;
            }
            CHECK(count == block->count);
        }
    }
    CHECK(seen_fields == field_count && seen_blocks == (list ? list->count : 0));
    fclose(file);
    dlclose(module);
    printf("ATTO_ACTOR_INTERFACE_IMAGE_MATCH actor=%s fields=%" PRIu64 " migrations=%" PRIu64 "\n",
           actor, seen_fields, seen_blocks);
    return 0;
}

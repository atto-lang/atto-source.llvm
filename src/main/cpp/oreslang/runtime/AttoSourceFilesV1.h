#ifndef ATTO_SOURCE_FILES_V1_H
#define ATTO_SOURCE_FILES_V1_H
#include "NativeSourceRootV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* The two file operations under std.fs (atto-spec language/hosted-async-http-fs-v1.md).
 * The caller waits without blocking a worker. A failure has the name of an
 * FsErrorKind as its message. Paths are beneath the folder in which the
 * program was started, and it may use what --allow-read and --allow-write
 * name. A write replaces the whole file, or changes nothing. */
int32_t atto_source_fs_read_text(int64_t path, int64_t pc);
int32_t atto_source_fs_read_text_result(int64_t *out, OresSourceErrorV1 *error);
int32_t atto_source_fs_write_text(int64_t path, int64_t text, int64_t pc);
int32_t atto_source_fs_write_text_result(OresSourceErrorV1 *error);
#ifdef __cplusplus
}
#endif
#endif

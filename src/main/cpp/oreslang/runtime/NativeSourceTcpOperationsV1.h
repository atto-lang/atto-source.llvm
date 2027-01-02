#ifndef ORES_SOURCE_TCP_OPERATIONS_V1_H
#define ORES_SOURCE_TCP_OPERATIONS_V1_H
#include "NativeSourceRootV1.h"
#ifdef __cplusplus
extern "C" {
#endif
/* Generic numeric TCP runtime capability operations. Stage success is READY
 * or PARKED; ordinary typed host failures are consumed in the result call. */
int32_t ores_source_cli_net_listen(int64_t host, int64_t port, int64_t pc);
int32_t ores_source_cli_net_listen_result(int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_net_accept(int64_t listener, int64_t pc);
int32_t ores_source_cli_net_accept_result(int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_net_local_port(int64_t listener, int64_t pc);
int32_t ores_source_cli_net_local_port_result(int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_net_split(int64_t connection, int64_t *reader, int64_t *writer, OresSourceErrorV1 *error);
int32_t ores_source_cli_net_read(int64_t reader, int64_t max, int64_t pc);
int32_t ores_source_cli_net_read_result(int64_t *out, OresSourceErrorV1 *error);
int32_t ores_source_cli_net_write(int64_t writer, int64_t bytes, int64_t pc);
int32_t ores_source_cli_net_write_result(OresSourceErrorV1 *error);
int32_t ores_source_cli_net_close(int64_t capability, int64_t pc);
int32_t ores_source_cli_net_close_result(OresSourceErrorV1 *error);
int32_t ores_source_cli_sleep(int64_t ms, int64_t pc);
int32_t ores_source_cli_sleep_result(OresSourceErrorV1 *error);
#ifdef __cplusplus
}
#endif
#endif

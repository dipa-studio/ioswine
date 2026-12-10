#pragma once
#include "ipc.h"
#include "xpcwire.h"

enum { TB_MAX = 512 * 1024, TB_PAGE = 16384, TB_JOBS = 4, TB_CALL = 0x40000000 };
/* bytes[] = exact CPX dictionary, followed by logical bytes of each data
 * memory entry in descriptor order. No port name, VM address or credential. */
struct tb_frame {
    uint64_t id;
    uint32_t msgid, ool, count, cpx, total;
    uint32_t lengths[XW_MAX_DESCS]; /* derived from CPX, never trusted from wire */
    uint8_t bytes[TB_MAX];
};
int tb_inspect(struct tb_frame *f, int request);
int tb_unsupported_op(const struct tb_frame *f);
void tb_error(struct tb_frame *f);
int tb_equal(const char *a, const char *b);
int64_t tb_now(void);
int tb_write_frame(int fd, struct tb_frame *f, int64_t deadline);
int tb_read_frame(int fd, struct tb_frame *f, int request, int64_t deadline);
int tb_credential(int fd, uint32_t *pid, int64_t deadline);
int tb_socket(const char *path, int server);
int tb_accept(int fd);
void tb_close(int fd);
int tb_start_worker(void);
void tb_worker(void);

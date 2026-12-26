#ifndef DAP_SOCKET_H
#define DAP_SOCKET_H

// Small TCP layer for the debug adapter: one listening socket and one client.

#include <stddef.h>
#include <stdint.h>

typedef intptr_t dap_socket_t;
#define DAP_INVALID_SOCKET ((dap_socket_t)-1)

int dap_net_init(void);
void dap_net_shutdown(void);

// Listens on host:port without blocking. Returns DAP_INVALID_SOCKET on failure.
dap_socket_t dap_net_listen(const char *host, int port);

// Accepts a pending connection, waiting up to timeout_ms (0 polls).
dap_socket_t dap_net_accept(dap_socket_t listener, int timeout_ms);

// 1 readable, 0 timeout, -1 error.
int dap_net_wait_readable(dap_socket_t s, int timeout_ms);

// Bytes read, 0 when nothing is available, -1 when the peer closed or failed.
int dap_net_recv(dap_socket_t s, char *buf, size_t len);

// 0 on success, -1 on failure.
int dap_net_send_all(dap_socket_t s, const char *buf, size_t len);

void dap_net_close(dap_socket_t s);

#endif // DAP_SOCKET_H

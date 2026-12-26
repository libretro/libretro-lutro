#include "dap_socket.h"

#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
typedef int dap_socklen_t;
#define DAP_RAW(s) ((SOCKET)(s))
#define DAP_NFDS(s) 0
#define DAP_WOULD_BLOCK() (WSAGetLastError() == WSAEWOULDBLOCK)
#define DAP_INTERRUPTED() (WSAGetLastError() == WSAEINTR)
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
typedef socklen_t dap_socklen_t;
#define DAP_RAW(s) ((int)(s))
#define DAP_NFDS(s) ((int)(s) + 1)
#define DAP_WOULD_BLOCK() (errno == EAGAIN || errno == EWOULDBLOCK)
#define DAP_INTERRUPTED() (errno == EINTR)
#endif

#if defined(MSG_NOSIGNAL)
#define DAP_SEND_FLAGS MSG_NOSIGNAL
#else
#define DAP_SEND_FLAGS 0
#endif

int dap_net_init(void)
{
#ifdef _WIN32
   WSADATA data;
   return WSAStartup(MAKEWORD(2, 2), &data) == 0 ? 0 : -1;
#else
   return 0;
#endif
}

void dap_net_shutdown(void)
{
#ifdef _WIN32
   WSACleanup();
#endif
}

static void dap_set_nonblocking(dap_socket_t s)
{
#ifdef _WIN32
   u_long on = 1;
   ioctlsocket((SOCKET)s, FIONBIO, &on);
#else
   int flags = fcntl(DAP_RAW(s), F_GETFL, 0);
   fcntl(DAP_RAW(s), F_SETFL, flags | O_NONBLOCK);
#endif
}

static void dap_set_options(dap_socket_t s)
{
   int one = 1;
   setsockopt(DAP_RAW(s), IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
#ifdef SO_NOSIGPIPE
   setsockopt(DAP_RAW(s), SOL_SOCKET, SO_NOSIGPIPE, (const char *)&one, sizeof(one));
#endif
}

void dap_net_close(dap_socket_t s)
{
   if (s == DAP_INVALID_SOCKET)
      return;
#ifdef _WIN32
   closesocket((SOCKET)s);
#else
   close(DAP_RAW(s));
#endif
}

dap_socket_t dap_net_listen(const char *host, int port)
{
   struct addrinfo hints, *res = NULL, *it;
   char service[16];
   dap_socket_t s = DAP_INVALID_SOCKET;

   memset(&hints, 0, sizeof(hints));
   hints.ai_family = AF_UNSPEC;
   hints.ai_socktype = SOCK_STREAM;
   hints.ai_flags = AI_PASSIVE;
   snprintf(service, sizeof(service), "%d", port);

   if (getaddrinfo(host && *host ? host : NULL, service, &hints, &res) != 0)
      return DAP_INVALID_SOCKET;

   for (it = res; it; it = it->ai_next)
   {
      int one = 1;
#ifdef _WIN32
      SOCKET raw = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
      if (raw == INVALID_SOCKET)
         continue;
      s = (dap_socket_t)raw;
#else
      int raw = socket(it->ai_family, it->ai_socktype, it->ai_protocol);
      if (raw < 0)
         continue;
      s = (dap_socket_t)raw;
#endif
      setsockopt(DAP_RAW(s), SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
      if (bind(DAP_RAW(s), it->ai_addr, (dap_socklen_t)it->ai_addrlen) == 0 && listen(DAP_RAW(s), 1) == 0)
         break;
      dap_net_close(s);
      s = DAP_INVALID_SOCKET;
   }
   freeaddrinfo(res);

   if (s != DAP_INVALID_SOCKET)
      dap_set_nonblocking(s);
   return s;
}

static int dap_wait(dap_socket_t s, int timeout_ms, int for_write)
{
   fd_set set;
   struct timeval tv;
   int r;

   FD_ZERO(&set);
   FD_SET(s, &set);
   tv.tv_sec = timeout_ms / 1000;
   tv.tv_usec = (timeout_ms % 1000) * 1000;

   r = select(DAP_NFDS(s), for_write ? NULL : &set, for_write ? &set : NULL, NULL, timeout_ms < 0 ? NULL : &tv);
   if (r < 0)
      return DAP_INTERRUPTED() ? 0 : -1;
   return r > 0 ? 1 : 0;
}

int dap_net_wait_readable(dap_socket_t s, int timeout_ms)
{
   return dap_wait(s, timeout_ms, 0);
}

dap_socket_t dap_net_accept(dap_socket_t listener, int timeout_ms)
{
   dap_socket_t c;

   if (listener == DAP_INVALID_SOCKET)
      return DAP_INVALID_SOCKET;
   if (timeout_ms != 0 && dap_wait(listener, timeout_ms, 0) <= 0)
      return DAP_INVALID_SOCKET;

#ifdef _WIN32
   {
      SOCKET raw = accept((SOCKET)listener, NULL, NULL);
      if (raw == INVALID_SOCKET)
         return DAP_INVALID_SOCKET;
      c = (dap_socket_t)raw;
   }
#else
   {
      int raw = accept(DAP_RAW(listener), NULL, NULL);
      if (raw < 0)
         return DAP_INVALID_SOCKET;
      c = (dap_socket_t)raw;
   }
#endif
   dap_set_nonblocking(c);
   dap_set_options(c);
   return c;
}

int dap_net_recv(dap_socket_t s, char *buf, size_t len)
{
   int n = (int)recv(DAP_RAW(s), buf, (int)len, 0);
   if (n > 0)
      return n;
   if (n == 0)
      return -1;
   if (DAP_WOULD_BLOCK() || DAP_INTERRUPTED())
      return 0;
   return -1;
}

int dap_net_send_all(dap_socket_t s, const char *buf, size_t len)
{
   while (len > 0)
   {
      int n = (int)send(DAP_RAW(s), buf, (int)len, DAP_SEND_FLAGS);
      if (n > 0)
      {
         buf += n;
         len -= (size_t)n;
         continue;
      }
      if (n < 0 && (DAP_WOULD_BLOCK() || DAP_INTERRUPTED()))
      {
         if (dap_wait(s, 5000, 1) <= 0)
            return -1;
         continue;
      }
      return -1;
   }
   return 0;
}

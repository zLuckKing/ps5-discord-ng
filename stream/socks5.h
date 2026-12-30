#ifndef DNG_SOCKS5_H
#define DNG_SOCKS5_H
#include <stddef.h>
#include <sys/types.h>
#include <stdint.h>
#include <sys/socket.h>
#include <netinet/in.h>

typedef struct { int enabled; int fallback_direct; char host[128]; uint16_t port; char username[128]; char password[128]; } socks5_config_t;
typedef struct { int control_fd; struct sockaddr_in relay; } socks5_udp_t;
void socks5_config_get(socks5_config_t *out);
int socks5_config_set(const socks5_config_t *cfg);
int socks5_tcp_connect(const char *host, uint16_t port);
int socks5_udp_associate(socks5_udp_t *out);
ssize_t socks5_udp_send(socks5_udp_t *s, int fd, const void *buf, size_t len, const char *dst_ip, uint16_t dst_port);
ssize_t socks5_udp_recv(socks5_udp_t *s, int fd, void *buf, size_t cap, int flags);
void socks5_udp_close(socks5_udp_t *s);
#endif

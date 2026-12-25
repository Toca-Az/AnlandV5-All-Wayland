#ifndef WAYSHIM_CONSUMER_SOCKET_UTILS_H
#define WAYSHIM_CONSUMER_SOCKET_UTILS_H

#include <stddef.h>

int send_all(int fd, const void *buf, size_t len);
int open_unix_listener(const char *path, int sock_type, const char *log_tag);

#endif /* WAYSHIM_CONSUMER_SOCKET_UTILS_H */

#ifndef __MY_TOOLS_H_20220301__
#define __MY_TOOLS_H_20220301__

#include "nd_core.h"

/// IP + ETH head + ETH tail
#define MY_IP_ETH_HDR_LEN   (24 + 14 + 4) 

#ifdef __cplusplus
extern "C" {
#endif

int 
tcp_send(ND_SOCKET s, void *buf, int buf_len);

int 
tcp_recv(ND_SOCKET s, void *buf, int buf_len);

int
addr_to_str(char* buf, struct sockaddr *addr, int socklen);

int
my_get_inetaddr_info(const char *host, const char *port, struct sockaddr *so_addr, int ipv6);


/// @addr: ip:port
int
my_parser_addr_str(const char *addr, struct sockaddr *a, int ipv6);

int
my_parser_bytes_str(const char *str);

int
my_parser_usec_str(const char *str);

void 
my_rate_to_str(nd_uint64_t rate, char *buf);

#ifdef __cplusplus
}
#endif
#endif /// __MY_TOOLS_H_20220301__
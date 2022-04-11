/** Copyright (c) All rights reserved.
*
* File:		tcp_s
* Version��	1.0
* Author:	Fan tao tao
* Email:	359547629@qq.com
* Date:		2022/03/14
* Note:
*
*/

#include "my_tools.h"
#include "my_protocol.h"
#include <event2/listener.h>
#include <event2/util.h>
#include <event2/event.h>
#include <getopt.h>
#include <assert.h>

#ifdef _WIN32
#include "getopt.h"
#endif

#define my_log(level, fmt, ...) \
	nd_log(&g_global->log, (level), 1, (fmt), ## __VA_ARGS__)

typedef struct
{
	int listen_port;
	int tmo;
	int max_once_io_bytes;
}config_t;

typedef struct
{
	config_t cfg;
	int cnn_cnt;
	int old_cnn_cnt;
	nd_log_info_t log;
	nd_queue_t nowait_io_que;
	struct event *nowait_io_tm_ev;
	struct event *tick_tm_ev;

	struct event_base *base;
	struct evconnlistener *listener;
	unsigned nowait_io_tm_setup : 1;
}global_data_t;

global_data_t *g_global = NULL;

typedef struct
{
	nd_queue_node_t nowait_qnode;
	evutil_socket_t fd;
	struct event_base *base;
	struct event *rd_ev;
	struct event *wr_ev;
	packet_t *rd_pkt;
	packet_t *wr_pkt;
	char hd[HEAD_LEN];
	int hd_pos;
	int once_rd_bytes;
	int once_wr_bytes;
	unsigned int ping_cnt;

	unsigned in_nowait_q : 1;
	unsigned nowait_rd : 1;
	unsigned nowait_wr : 1;
	unsigned nowait_close : 1;
	unsigned error : 1;
}conn_t;

static void 
__listener_cb(struct evconnlistener *, evutil_socket_t,
						struct sockaddr *, int socklen, void *);
static void 
__conn_write_cb(evutil_socket_t fd, short event, void *arg);
static void 
__conn_read_cb(evutil_socket_t fd, short event, void *arg);
static void
__conn_do_write(conn_t *c);
static void
__conn_do_read(conn_t *c);

static void
__global_nowait_io_tmo_cb(evutil_socket_t fd, short event, void *arg);

static void
__global_tick_tmo_cb(evutil_socket_t fd, short event, void *arg);

static conn_t* 
conn_new(evutil_socket_t fd, struct event_base *base);
static void 
conn_free(conn_t *c);
static int 
conn_add_wait_read(conn_t *c);
static int 
conn_add_wait_write(conn_t *c);
static int
conn_add_nowait_read(conn_t *c);
static int
conn_add_nowait_write(conn_t *c);
static void 
conn_process_packet(conn_t *c, packet_t *pkt);

static void
conn_do_nowait_io(conn_t *c);


static global_data_t*
global_new()
{
	g_global = nd_calloc(sizeof(global_data_t));
	if (!g_global)
		return NULL;

	return g_global;
}

static int
global_init()
{
	struct sockaddr_in sin = { 0 };

	nd_queue_init(&g_global->nowait_io_que);

	g_global->base = event_base_new();
	if (!g_global->base) {
		printf("event_base_new() error\n");
		return -1;
	}

	g_global->nowait_io_tm_ev = event_new(g_global->base, -1, 0, __global_nowait_io_tmo_cb, g_global->base);
	g_global->tick_tm_ev = event_new(g_global->base, -1, EV_PERSIST, __global_tick_tmo_cb, g_global->base);

	sin.sin_family = AF_INET;
	sin.sin_port = htons(g_global->cfg.listen_port);

	g_global->listener = evconnlistener_new_bind(g_global->base, __listener_cb, (void *)g_global->base,
		LEV_OPT_REUSEABLE | LEV_OPT_CLOSE_ON_FREE, -1,
		(struct sockaddr*)&sin,
		sizeof(sin));

	if (!g_global->listener) {
		printf("evconnlistener_new_bind() error\n");
		return -1;
	}

	printf("listen at %d\n", g_global->cfg.listen_port);

	if (g_global->tick_tm_ev) {
		struct timeval t = { 1, 0 };
		event_add(g_global->tick_tm_ev, &t);
	}

	return 0;
}

static void
global_free()
{
	if (!g_global) return;

	if (g_global->nowait_io_tm_ev) event_free(g_global->nowait_io_tm_ev);
	if (g_global->tick_tm_ev) event_free(g_global->tick_tm_ev);
	if (g_global->listener) evconnlistener_free(g_global->listener);
	if (g_global->base) event_base_free(g_global->base);

	nd_free(g_global);
}

static void
global_setup_nowait_tm()
{
	struct timeval t = { 0, 0 };

	if (g_global->nowait_io_tm_setup)
		return;

	event_add(g_global->nowait_io_tm_ev, &t);
	g_global->nowait_io_tm_setup = 1;
}

static void
global_insert_nowait_q(conn_t *c)
{
	global_setup_nowait_tm();
	if (!c->in_nowait_q) {
		nd_queue_insert_tail(&g_global->nowait_io_que, &c->nowait_qnode);
		c->in_nowait_q = 1;
	}
}

static void
__global_nowait_io_tmo_cb(evutil_socket_t fd, short event, void *arg)
{
	nd_queue_t que;
	nd_queue_t *node;
	conn_t* c;

	g_global->nowait_io_tm_setup = 0;

	if (nd_queue_is_empty(&g_global->nowait_io_que))
		return;

	/// copy, ��ֹ���������б���������
	nd_queue_init(&que);
	nd_queue_copy(&g_global->nowait_io_que, &que);
	nd_queue_clear(&g_global->nowait_io_que);

	while (!nd_queue_is_empty(&que)) {
		node = nd_queue_head(&que);
		c = nd_queue_data(node, conn_t, nowait_qnode);
		nd_queue_remove(node);
		nd_assert(c->in_nowait_q);
		c->in_nowait_q = 0;
		conn_do_nowait_io(c);
	}
}

static conn_t*
conn_new(evutil_socket_t fd, struct event_base *base)
{
	conn_t *c;
	c = nd_calloc(sizeof(conn_t));
	if (!c)
		return NULL;

	c->fd = fd;
	evutil_make_socket_nonblocking(c->fd);

	c->base = base;

	c->rd_ev = event_new(c->base, c->fd, EV_READ, __conn_read_cb, c);
	c->wr_ev = event_new(c->base, c->fd, EV_WRITE, __conn_write_cb, c);

	g_global->cnn_cnt++;
	return c;
}

static void
conn_free(conn_t *c)
{
	nd_assert(g_global->cnn_cnt > 0);
	g_global->cnn_cnt--;

	if (c->in_nowait_q) nd_queue_remove(&c->nowait_qnode);

	if (c->rd_ev) event_free(c->rd_ev);
	if (c->wr_ev) event_free(c->wr_ev);
	if (c->rd_pkt) packet_free(c->rd_pkt);
	if (c->wr_pkt) packet_free(c->wr_pkt);

	if (c->fd != -1) evutil_closesocket(c->fd);

	nd_free(c);
}

static int
conn_add_wait_read(conn_t *c)
{
	struct timeval t;
	t.tv_sec = g_global->cfg.tmo;
	t.tv_usec = 0;
	event_add(c->rd_ev, &t);
	return 0;
}

static int
conn_add_wait_write(conn_t *c)
{
	struct timeval t;
	t.tv_sec = g_global->cfg.tmo;
	t.tv_usec = 0;
	event_add(c->rd_ev, &t);
	return 0;
}

static int
conn_add_nowait_read(conn_t *c)
{
	global_insert_nowait_q(c);
	c->nowait_rd = 1;
	return 0;
}

static int
conn_add_nowait_write(conn_t *c)
{
	global_insert_nowait_q(c);
	c->nowait_wr = 1;
	return 0;
}

static int
conn_add_nowait_close(conn_t *c)
{
	global_insert_nowait_q(c);
	c->nowait_close = 1;
	return 0;
}

static void
conn_do_nowait_io(conn_t *c)
{
	c->in_nowait_q = 0;

	if (c->nowait_close) {
		c->nowait_close = 0;
		conn_free(c);
		return;
	}

	if (c->nowait_rd) {
		c->nowait_rd = 0;
		__conn_do_read(c);
	}
	if (c->nowait_wr) {
		c->nowait_wr = 0;
		__conn_do_write(c);
	}
}

static void
__conn_do_write(conn_t *c)
{
	int r, max_write;
	head_t h;

	if (!c->wr_pkt || 
		c->wr_pkt->rd_pos >= c->wr_pkt->wr_pos ||
		c->wr_pkt->wr_pos == 0) {
		my_log(ND_LOG_LV_ERROR, "bug: __conn_write_cb");
		nd_assert(0);
		conn_add_nowait_close(c);
		return;
	}

	hd_cdr_read(&h, c->wr_pkt->buf);

	max_write = c->wr_pkt->wr_pos - c->wr_pkt->rd_pos;
	if (g_global->cfg.max_once_io_bytes > 0) {
		max_write = nd_min(max_write, g_global->cfg.max_once_io_bytes);
	}

	r = tcp_send(c->fd, c->wr_pkt->buf + c->wr_pkt->rd_pos, max_write);
	if (r == -2) {
		/// retry
		conn_add_wait_write(c);
		return;
	}
	if (r <= 0) {
		conn_add_nowait_close(c);
		return;
	}

	c->wr_pkt->rd_pos += r;
	if (c->wr_pkt->rd_pos < c->wr_pkt->wr_pos) {
		conn_add_nowait_write(c);
		return;
	}

	/// send finished
	switch (h.cmd) {
	case HD_CMD_ECHO:
	case HD_CMD_QUERY:
	case HD_CMD_SHOT:
	default:
	{
		packet_recycle(c->wr_pkt);
		/// ֱ�Ӷ��������ɶ�����ע����¼�
		conn_add_nowait_read(c);
	}
	break;
	}
}

static void
__conn_write_cb(evutil_socket_t fd, short event, void *arg)
{
	conn_t *c = (conn_t *)arg;

	if (event & EV_TIMEOUT) {
		my_log(ND_LOG_LV_ERROR, "send timeout fd=%d", c->fd);
		conn_add_nowait_close(c);
		return;
	}
	__conn_do_write(c);
}

static void
__conn_do_read(conn_t *c)
{
	int r;
	head_t h;

	/// 1. read header
	if (c->hd_pos < HEAD_LEN) {
		r = tcp_recv(c->fd, c->hd + c->hd_pos, HEAD_LEN - c->hd_pos);
		if (r == -2) {
			/// retry
			conn_add_wait_read(c);
			return;
		}
		if (r <= 0) {
			conn_add_nowait_close(c);
			return;
		}

		c->hd_pos += r;
		if (c->hd_pos < HEAD_LEN) {
			conn_add_nowait_read(c);
			return;
		}

		hd_cdr_read(&h, c->hd);
		if (h.len > PKT_MAX_SIZE || h.ack_len + HEAD_LEN > PKT_MAX_SIZE) {
			my_log(ND_LOG_LV_ERROR, "read a invalid packet: len=%u, ack_len=%u", h.len, h.ack_len);
			conn_add_nowait_close(c);
			return;
		}

		if (c->rd_pkt) {
			packet_recycle(c->rd_pkt);
			if (0 != packet_resize(c->rd_pkt, h.len)) {
				packet_free(c->rd_pkt);
				c->rd_pkt = NULL;
			}
		}
		else {
			c->rd_pkt = packet_new(h.len);
		}
	
		if (!c->rd_pkt) {
			my_log(ND_LOG_LV_ERROR, "out of memory fd=%d", c->fd);
			conn_add_nowait_close(c);
			return;
		}
		memcpy(c->rd_pkt->buf, c->hd, HEAD_LEN);
		c->rd_pkt->wr_pos = HEAD_LEN;
	}
	else {
		hd_cdr_read(&h, c->rd_pkt->buf);
	}

	/// 2. read body
	if (c->rd_pkt->wr_pos < (int)h.len) {
		int max_read = h.len - c->rd_pkt->wr_pos;
		if (g_global->cfg.max_once_io_bytes > 0) {
			max_read = nd_min(max_read, g_global->cfg.max_once_io_bytes);
		}

		r = tcp_recv(c->fd, c->rd_pkt->buf + c->rd_pkt->wr_pos, max_read);
		if (r == -2) {
			/// retry
			conn_add_wait_read(c);
			return;
		}
		if (r <= 0) {
			conn_add_nowait_close(c);
			return;
		}

		c->once_rd_bytes += r;
		c->rd_pkt->wr_pos += r;
		if (c->rd_pkt->wr_pos < (int)h.len) {
			conn_add_nowait_read(c);
			return;
		}
	}

	/// reset 
	c->hd_pos = 0;

	/// 3. read finished
	conn_process_packet(c, c->rd_pkt);
	packet_recycle(c->rd_pkt);
}

static void
__conn_read_cb(evutil_socket_t fd, short event, void *arg)
{
	conn_t *c = (conn_t *)arg;

	if (event & EV_TIMEOUT) {
		my_log(ND_LOG_LV_ERROR, "recv timeout fd=%d", c->fd);
		conn_add_nowait_close(c);
		return;
	}

	if (!(event & EV_READ)) {
		my_log(ND_LOG_LV_ERROR, "bug: rd_disable = 1");
		nd_assert(0);
		conn_add_nowait_close(c);
		return;
	}

	__conn_do_read(c);
}

static void
conn_process_packet(conn_t *c, packet_t *pkt)
{
	head_t h;
	hd_cdr_read(&h, pkt->buf);

	switch (h.cmd) {
	case HD_CMD_ECHO:
		{
			if (c->wr_pkt) {
				packet_recycle(c->wr_pkt);
				if (0 != packet_resize(c->wr_pkt, h.len)) {
					packet_free(c->wr_pkt);
					c->wr_pkt = NULL;
				}
			}
			else {
				c->wr_pkt = packet_new(h.len);
			}
			
			if (!c->wr_pkt) {
				my_log(ND_LOG_LV_ERROR, "out of memory fd=%d", c->fd);
				conn_add_nowait_close(c);
				return;
			}

			h.flag |= HD_FLAG_ACK;
			hd_cdr_write(&h, c->wr_pkt->buf);
			memcpy(c->wr_pkt->buf + HEAD_LEN, pkt->buf + HEAD_LEN, h.len - HEAD_LEN);
			c->wr_pkt->wr_pos = h.len;
			/// ֱ��д��������д����ע��д�¼�
			conn_add_nowait_write(c);
		}
		break;
	case HD_CMD_QUERY:
		{
			h.len = h.ack_len + HEAD_LEN;
			h.ack_len = 0;
			h.flag |= HD_FLAG_ACK;

			if (c->wr_pkt) {
				packet_recycle(c->wr_pkt);
				if (0 != packet_resize(c->wr_pkt, h.len)) {
					packet_free(c->wr_pkt);
					c->wr_pkt = NULL;
				}
			}
			else {
				c->wr_pkt = packet_new(h.len);
			}

			if (!c->wr_pkt) {
				my_log(ND_LOG_LV_ERROR, "out of memory fd=%d", c->fd);
				conn_add_nowait_close(c);
				return;
			}

			hd_cdr_write(&h, c->wr_pkt->buf);
			/// �����������ݼ���
			c->wr_pkt->wr_pos = h.len;

			/// ֱ��д��������д����ע��д�¼�
			conn_add_nowait_write(c);
		}
		break;
	case HD_CMD_SHOT:
		{
			/// shot ģʽֻ����д
			/// ֱ�Ӷ��������ɶ�����ע����¼�
			conn_add_nowait_read(c);
		}
		break;
	default:
		{
			my_log(ND_LOG_LV_ERROR, "read a invalid packet: cmd=%d", h.cmd);
			conn_add_nowait_close(c);
		}
		break;
	}
}

static void
__listener_cb(struct evconnlistener *listener, evutil_socket_t fd,
struct sockaddr *sa, int socklen, void *user_data)
{
	struct event_base *base = user_data;
	conn_t *c;
	char addr_str[64];

	addr_to_str(addr_str, sa, socklen);
	my_log(ND_LOG_LV_INFO, "accept a new connection: fd=%d, addr=%s", fd, addr_str);

	c = conn_new(fd, base);
	if (!c) {
		my_log(ND_LOG_LV_ERROR, "conn_new() error");
		evutil_closesocket(fd);
		return;
	}

	conn_add_wait_read(c);
}

static void
__global_tick_tmo_cb(evutil_socket_t fd, short event, void *arg)
{
	if (g_global->old_cnn_cnt != g_global->cnn_cnt) {
		g_global->old_cnn_cnt = g_global->cnn_cnt;
		my_log(ND_LOG_LV_INFO, "cnn_cnt=%u", g_global->cnn_cnt);
	}
}

static void
print_arg()
{
	static const char* str = "tcp_s [option]:\n"
		"     -p: listen port\n"
		"     -o: time out(u: us, m: ms, s: sec)\n"
		"     -L: max_once_io_bytes(b: bytes, k: KB, m: MB)\n"
		"     -l: enable log\n"
		"     -h: help\n"
		"eg: tcp_s -p 6000 -l"
		;
	printf("%s", str);
}

static int
parse_arg(config_t *cfg, int argc, char **argv)
{
	int opt = 0;

	cfg->tmo = 30*1000;
	cfg->listen_port = 0;

	while ((opt = getopt(argc, argv, "p:o:L:hl")) != -1) {
		switch (opt) {
		case 'p':
			cfg->listen_port = atoi(optarg);
			printf("-p, listen_port = %d\n", cfg->listen_port);
			break;
		case 'o':
			cfg->tmo = my_parser_usec_str(optarg);
			cfg->tmo /= 1000 * 1000;
			printf("-o, tmo = %d sec\n", cfg->tmo);
			break;
		case 'L':
			{
				cfg->max_once_io_bytes = my_parser_bytes_str(optarg);
				printf("-L, max_once_io_bytes = %d\n", cfg->max_once_io_bytes);
			}
			break;
		case 'h':
			print_arg();
			break;
		case 'l':
			printf("-l, log = on\n");
			g_global->log.config.level = 0xffff;
			g_global->log.config.opt = ND_LOG_OPT_CONSOLE;
			break;
		}
	}

	if (cfg->listen_port == 0) {
		printf("invalid listen_port\n");
		return -1;
	}
	return 0;
}

int
main(int argc, char **argv)
{
#ifdef _WIN32
	WSADATA wsa_data;
	WSAStartup(0x0201, &wsa_data);
#endif

	if (!global_new()) {
		return -1;
	}

	if (0 != parse_arg(&g_global->cfg, argc, argv)) {
		printf("parse_arg error\n");
		print_arg();
		goto do_end;
	}

	if (0 != global_init()) {
		printf("global_init() error\n");
		goto do_end;
	}

	event_base_dispatch(g_global->base);

do_end:	
	global_free();
	printf("app exit\n");
	return 0;
}
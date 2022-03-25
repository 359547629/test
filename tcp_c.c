/** Copyright (c) All rights reserved.
*
* File:		tcp_c
* Version：	1.0
* Author:	Fan tao tao
* Email:	359547629@qq.com
* Date:		2022/03/15
* Note:
*
*/

#include "my_tools.h"
#include "my_protocol.h"
#include <event2/bufferevent.h>
#include <event2/buffer.h>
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
	/// ping间隔时间
	int ping_interval_tm;
	int data_len;
	int ack_len;
	int ping_cnt;
	int mode;
	int max_cnn_cnt;
	int max_once_io_bytes;
}config_t;

typedef struct
{
	config_t cfg;
	int cnn_cnt;
	int pending_cnn_cnt;
	int try_cnn_cnt;
	nd_log_info_t log;
	struct sockaddr_in serv_addr;
	nd_queue_t nowait_io_que;
	struct event *nowait_io_tm_ev;
	struct event *tick_tm_ev;
	struct event_base *base;

	struct {
		nd_uint_t min_rtt;
		nd_uint_t max_rtt;
		nd_uint_t smp_rtt;
		struct {
			nd_uint_t ave;
			nd_uint_t sum;
			nd_uint_t cnt;
		}average_rtt_info;
		int rtt_update;
		nd_uint_t qps;

		nd_uint_t ping_cnt;
		nd_uint_t ping_ack_cnt;
	}info;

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
	struct event *ping_tm_ev;
	packet_t *rd_pkt;
	packet_t *wr_pkt;
	char hd[HEAD_LEN];
	int hd_pos;
	int once_rd_bytes;
	int once_wr_bytes;
	unsigned int ping_cnt;
	nd_uint64_t ping_start_us;

	unsigned in_nowait_q : 1;
	unsigned nowait_rd : 1;
	unsigned nowait_wr : 1;
	unsigned nowait_close : 1;
	unsigned error : 1;
}conn_t;

static void
__conn_write_cb(evutil_socket_t fd, short event, void *arg);
static void
__conn_read_cb(evutil_socket_t fd, short event, void *arg);
static void
__conn_ping_tmo_cb(evutil_socket_t fd, short event, void *arg);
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
conn_update_info(conn_t *c, packet_t *pkt, head_t *h);

static void
conn_do_nowait_io(conn_t *c);

static int
do_connect(struct event_base *base);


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
	nd_queue_init(&g_global->nowait_io_que);

	g_global->base = event_base_new();
	if (!g_global->base) {
		printf("event_base_new() error\n");
		return -1;
	}

	g_global->nowait_io_tm_ev = event_new(g_global->base, -1, 0, __global_nowait_io_tmo_cb, g_global->base);
	g_global->tick_tm_ev = event_new(g_global->base, -1, EV_PERSIST, __global_tick_tmo_cb, g_global->base);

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

	/// copy, 防止遍历过程中被反复添加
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

	c->ping_tm_ev = event_new(c->base, -1, 0, __conn_ping_tmo_cb, c);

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
	if (c->ping_tm_ev) event_free(c->ping_tm_ev);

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

static int
conn_make_cmd_packet(conn_t *c)
{
	head_t h;
	h.cmd = (nd_uint8_t)g_global->cfg.mode;
	h.ack_len = g_global->cfg.ack_len;
	h.ts = (nd_uint32_t)nd_get_ts();
	h.len = g_global->cfg.data_len + HEAD_LEN;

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
		return -1;
	}

	hd_cdr_write(&h, c->wr_pkt->buf);
	c->wr_pkt->wr_pos = h.len;
	return 0;
}

static void
conn_send_cmd(conn_t *c)
{
	if (g_global->cfg.ping_cnt > 0 && 
		(int)c->ping_cnt >= g_global->cfg.ping_cnt) {
		conn_add_nowait_close(c);
		return;
	}
	if (0 != conn_make_cmd_packet(c)) {
		conn_add_nowait_close(c);
		return;
	}
	if (g_global->cfg.ping_interval_tm <= 0) {
		conn_add_nowait_write(c);
	}
	else {
		struct timeval t;
		t.tv_sec = g_global->cfg.ping_interval_tm / (1000*1000);
		t.tv_usec = g_global->cfg.ping_interval_tm % (1000 * 1000);
		event_add(c->ping_tm_ev, &t);
	}
}

static void
__conn_ping_tmo_cb(evutil_socket_t fd, short event, void *arg)
{
	conn_t *c = (conn_t *)arg;
	__conn_do_write(c);
}

static void
__conn_do_write(conn_t *c)
{
	int r, max_write;
	head_t h;

	if (!c->wr_pkt || c->wr_pkt->rd_pos >= c->wr_pkt->wr_pos || c->wr_pkt->wr_pos == 0) {
		my_log(ND_LOG_LV_ERROR, "bug: __conn_write_cb");
		nd_assert(0);
		conn_add_nowait_close(c);
		return;
	}

	hd_cdr_read(&h, c->wr_pkt->buf);

	if (c->wr_pkt->rd_pos == 0) {
		nd_uint64_t ts = nd_get_ts();
		hd_set_ts(c->wr_pkt->buf, (nd_uint32_t)ts);
		c->ping_start_us = ts;
	}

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
	c->ping_cnt++;
	g_global->info.ping_cnt++;

	packet_recycle(c->wr_pkt);

	switch (h.cmd) {
	case HD_CMD_ECHO:
	case HD_CMD_QUERY:
	default:
		{	
			/// 直接读，若不可读则再注册读事件
			conn_add_nowait_read(c);
		}
		break;
	case HD_CMD_SHOT:
		conn_send_cmd(c);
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
			max_read = nd_min(max_read, (int)h.len - c->rd_pkt->wr_pos);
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
conn_process_packet(conn_t *c, packet_t *pkt)
{
	head_t h;

	hd_cdr_read(&h, pkt->buf);

	if (!(h.flag & HD_FLAG_ACK)) {
		my_log(ND_LOG_LV_ERROR, "invalid ack packet, fd=%d", c->fd);
		conn_add_nowait_close(c);
		return;
	}	

	conn_update_info(c, pkt, &h);

	switch (h.cmd) {
	case HD_CMD_ECHO:
	case HD_CMD_QUERY:
	default:
	{	
		/// 直接读，若不可读则再注册读事件
		conn_send_cmd(c);
	}
	break;
	case HD_CMD_SHOT:
		my_log(ND_LOG_LV_ERROR, "recv a shot ack");
		nd_assert(0);
		conn_add_nowait_close(c);
		break;
	}
}

static void
conn_update_info(conn_t *c, packet_t *pkt, head_t *h)
{
	nd_uint32_t rtt;
	nd_uint64_t ts = nd_get_ts();
#if 0
	rtt = (nd_uint32_t)(ts - h->ts);
#else
	rtt = (nd_uint32_t)(ts - c->ping_start_us);
#endif

	if (!g_global->info.rtt_update) {
		g_global->info.rtt_update = 1;
		g_global->info.max_rtt = g_global->info.min_rtt = rtt;
	}

	if (rtt < g_global->info.min_rtt) g_global->info.min_rtt = rtt;
	if (rtt > g_global->info.max_rtt) g_global->info.max_rtt = rtt;

	g_global->info.smp_rtt = rtt;

	g_global->info.average_rtt_info.sum += rtt;
	g_global->info.average_rtt_info.cnt++;
	g_global->info.average_rtt_info.ave = g_global->info.average_rtt_info.sum / g_global->info.average_rtt_info.cnt;

	g_global->info.qps++;
	g_global->info.ping_ack_cnt++;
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
__global_tick_tmo_cb(evutil_socket_t fd, short event, void *arg)
{
	int i;

	if (g_global->try_cnn_cnt > 0) {
		for (i = 0; i < g_global->try_cnn_cnt && i < 5000; i++) {
			do_connect(g_global->base);
			g_global->try_cnn_cnt--;
		}

		//printf("try to connect ...\n");
	}

#if 0
	static int xxx = 0;
	static nd_string_t str;
	if (xxx == 0) {
		xxx = 1;
		nd_string_init2(&str, 4028);
	}
	
	nd_string_append_fmt(&str, "cnn_cnt=%d, rtt_update=%d, min_rtt=%u, max_rtt=%u, ping_ack_cnt=%u\n",
		g_global->cnn_cnt,
		g_global->info.rtt_update,
		g_global->info.min_rtt,
		g_global->info.max_rtt,
		g_global->info.ping_ack_cnt);

	if (str.len > 1024) {
		printf("%s", str.data);
		nd_string_clear(&str);
	}
#else

	my_log(ND_LOG_LV_INFO, "cnn_cnt=%d, rtt: update=%d, min=%u, max=%u, smp=%u, ave=%u, qps=%u", 
		g_global->cnn_cnt,
		g_global->info.rtt_update,
		g_global->info.min_rtt,
		g_global->info.max_rtt,
		g_global->info.smp_rtt,
		g_global->info.average_rtt_info.ave,
		g_global->info.qps);
#endif
	g_global->info.rtt_update = 0;
	g_global->info.min_rtt = g_global->info.max_rtt = 0;
	g_global->info.smp_rtt = 0;
	g_global->info.qps = 0;
	memset(&g_global->info.average_rtt_info, 0, sizeof(g_global->info.average_rtt_info));
}

static void
__connect_cb(struct bufferevent *bev, short events, void *user_data)
{
	conn_t *c;
	struct event_base *base;
	evutil_socket_t fd;
	fd = bufferevent_getfd(bev);
	base = bufferevent_get_base(bev);

	nd_assert(g_global->pending_cnn_cnt > 0);

	if (g_global->pending_cnn_cnt > 0)
		g_global->pending_cnn_cnt--;

	if (!(events & BEV_EVENT_CONNECTED)) {
		my_log(ND_LOG_LV_ERROR, "connect failed\n");
		bufferevent_free(bev);
		evutil_closesocket(fd);
		return;
	}

	bufferevent_free(bev);

	c = conn_new(fd, base);
	if (!c) {
		my_log(ND_LOG_LV_ERROR, "conn_new() failed\n");
		evutil_closesocket(fd);
		return;
	}

	conn_send_cmd(c);
}

static int
do_connect(struct event_base *base)
{
	int r;
	struct bufferevent* bev;

	bev = bufferevent_socket_new(base, -1, 0);
	if (!bev) {
		my_log(ND_LOG_LV_ERROR, "create socket failed");
		return -1;
	}
	bufferevent_setcb(bev, NULL, NULL, __connect_cb, NULL);

	r = bufferevent_socket_connect(bev, (struct sockaddr*)&g_global->serv_addr, sizeof(g_global->serv_addr));
	if (-1 == r) {
		my_log(ND_LOG_LV_ERROR, "connect failed\n");
		bufferevent_free(bev);
		return -1;
	}

	g_global->pending_cnn_cnt++;

	return 0;
}

static void
print_arg()
{
	static const char* str = "tcp_c [option]:\n"
		"     -a: server ip:port\n"
		"     -c: number of connections\n"
		"     -d: ping data length (b: bytes, k: KB, m: MB)\n"
		"     -t: ping interval time(u: us, m: ms, s: sec)\n"
		"     -n: ping times\n"
		"     -m: ping mode: [echo] or [query] or [shot]\n"
		"     -r: valid in [query] mode, ack data length(b: bytes, k: KB, m: MB)\n"
		"     -o: time out(u: us, m: ms, s: sec)\n"
		"     -L: max_once_io_bytes(b: bytes, k: KB, m: MB)\n"
		"     -l: enable log\n"
		"     -h: help\n"
		"eg: tcp_c -m echo -a 127.0.0.1:6000 -c 1 -d 256 -t 1s -l\n"
		;
	printf("%s", str);
}

static int
parse_arg(config_t *cfg, int argc, char **argv)
{
	int opt = 0;
	int saddr_valid = 0;
	cfg->tmo = 30 * 1000;
	cfg->listen_port = 0;

	while ((opt = getopt(argc, argv, "a:c:d:t:n:m:r:o:L:hl")) != -1) {
		switch (opt) {
		case 'a':
			printf("-a, server addr = %s\n", optarg);
			if (0 != my_parser_addr_str(optarg, (struct sockaddr*)&g_global->serv_addr, 0)) {
				printf("-a, invalid server addr\n");
				return -1;
			}
			saddr_valid = 1;
			break;
		case 'c':
			cfg->max_cnn_cnt = atoi(optarg);
			printf("-c, max_cnn_cnt = %d\n", cfg->max_cnn_cnt);
			break;
		case 'd':
			{
				cfg->data_len = my_parser_bytes_str(optarg);

				if (cfg->data_len > PKT_MAX_SIZE - HEAD_LEN)
					cfg->data_len = PKT_MAX_SIZE - HEAD_LEN;
				if (cfg->data_len < 0)
					cfg->data_len = 0;
				printf("-d, data_len = %d\n", cfg->data_len);
			}
			break;
		case 'r':
			{
				cfg->ack_len = my_parser_bytes_str(optarg);

				if (cfg->ack_len > PKT_MAX_SIZE - HEAD_LEN)
					cfg->ack_len = PKT_MAX_SIZE - HEAD_LEN;
				printf("-r, ack_len = %d\n", cfg->ack_len);
			}
			break;
		case 'm':
			if (0 == strcmp("query", optarg))
				cfg->mode = HD_CMD_QUERY;
			else if (0 == strcmp("shot", optarg))
				cfg->mode = HD_CMD_SHOT;
			else
				cfg->mode = HD_CMD_ECHO;
			printf("-m, mode = %d [1: echo, 2: query, 3: shot]\n", cfg->mode);
			break;
		case 't':
			cfg->ping_interval_tm = my_parser_usec_str(optarg);
			printf("-t, ping_interval_tm = %d(us)\n", cfg->ping_interval_tm);
			break;
		case 'n':
			cfg->ping_cnt = atoi(optarg);
			printf("-n, ping_cnt = %d\n", cfg->ping_cnt);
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
	if (!saddr_valid) {
		printf("unset -a\n");
		return -1;
	}
	if (cfg->max_cnn_cnt == 0) {
		printf("unset -c\n");
		return -1;
	}
	if (cfg->mode == 0) {
		printf("unset -m\n");
		return -1;
	}
	if (cfg->mode == HD_CMD_QUERY && cfg->ack_len == 0) {
		printf("unset -r in [query] mode\n");
		return -1;
	}
	if (cfg->data_len == 0) {
		printf("unset -d\n");
		return -1;
	}

	g_global->try_cnn_cnt = cfg->max_cnn_cnt;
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
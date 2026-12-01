/* ubusdrop: test whether ubusd delivers every reply to a client that reads late.
 *   ubusdrop serve SOCKET                    object "test", methods small (~1 KB) and big (~50 KB)
 *   ubusdrop call SOCKET N PAUSE METHOD      N async calls, PAUSE s without reading, then count */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libubus.h>
#include <libubox/uloop.h>

static struct blob_buf out;
static char pad[50000];

static int reply(struct ubus_context *ctx, struct ubus_object *obj, struct ubus_request_data *req,
                 const char *method, struct blob_attr *msg, size_t size)
{
	blob_buf_init(&out, 0);
	pad[size - 1] = 0;
	blobmsg_add_string(&out, "pad", pad);
	pad[size - 1] = 'x';
	return ubus_send_reply(ctx, req, out.head);
}
static int m_small(struct ubus_context *c, struct ubus_object *o, struct ubus_request_data *r, const char *m, struct blob_attr *a) { return reply(c, o, r, m, a, 1000); }
static int m_big(struct ubus_context *c, struct ubus_object *o, struct ubus_request_data *r, const char *m, struct blob_attr *a) { return reply(c, o, r, m, a, sizeof(pad)); }
static const struct ubus_method methods[] = { { .name = "small", .handler = m_small }, { .name = "big", .handler = m_big } };
static struct ubus_object_type type = UBUS_OBJECT_TYPE("test", methods);
static struct ubus_object object = { .name = "test", .type = &type, .methods = methods, .n_methods = 2 };

static int done, ok;
static void complete_cb(struct ubus_request *r, int ret) { done++; if (!ret) ok++; }
static void stop(struct uloop_timeout *t) { uloop_end(); }

int main(int argc, char **argv)
{
	struct ubus_context *ctx;

	if (argc < 3) return 2;
	memset(pad, 'x', sizeof(pad));
	ctx = ubus_connect(argv[2]);
	if (!ctx) { fprintf(stderr, "can't connect to %s\n", argv[2]); return 1; }
	if (!strcmp(argv[1], "serve")) {
		uloop_init();
		ubus_add_uloop(ctx);
		if (ubus_add_object(ctx, &object)) return 1;
		uloop_run();
		return 0;
	} else {
		int n = atoi(argv[3]), pause = atoi(argv[4]), i;
		struct ubus_request *req = calloc(n, sizeof(*req));
		struct uloop_timeout t = { .cb = stop };
		static struct blob_buf b;
		uint32_t id;

		if (ubus_lookup_id(ctx, "test", &id)) { fprintf(stderr, "no test object\n"); return 1; }
		blob_buf_init(&b, 0);
		for (i = 0; i < n; i++) {
			if (ubus_invoke_async(ctx, id, argv[5], b.head, &req[i])) { n = i; break; }
			req[i].complete_cb = complete_cb;
			ubus_complete_request_async(ctx, &req[i]);
		}
		sleep(pause);
		uloop_init();
		ubus_add_uloop(ctx);
		uloop_timeout_set(&t, 8000);
		uloop_run();
		printf("%-5s N=%-4d pause=%d: completed %d (ok %d), never answered %d\n", argv[5], n, pause, done, ok, n - done);
	}
	return 0;
}

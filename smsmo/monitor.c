/*
 * smsmo monitor subcommand.
 *
 * Polls the modem through the same in-process API used by the CLI commands,
 * groups multipart SMS, delivers them over HTTP with libcurl, and deletes
 * from the modem only after a successful delivery. Failed deliveries stay
 * in the modem and are retried on the next poll.
 *
 * Licensed under Apache-2.0 (see LICENSE-2.0.txt).
 */
#define _GNU_SOURCE

#include <curl/curl.h>
#include <errno.h>
#include <poll.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "smsmo.h"

#define DEFAULT_CONF        "/etc/smsmo.conf"
#define DEFAULT_DEVICE      "/dev/ttyUSB0"
#define DEFAULT_POLL        5
#define DEFAULT_BAUD        115200
#define DEFAULT_LOCK_DIR    "/tmp/smsmo.lock"
#define DEFAULT_TEMPLATE    "📩 新短信\\n发件人: {{from}}\\n时间: {{time}}\\n内容: {{body}}"
#define FEISHU_TOKEN_URL    "https://open.feishu.cn/open-apis/auth/v3/tenant_access_token/internal"
#define FEISHU_SHEET_URL    "https://open.feishu.cn/open-apis/sheets/v2/spreadsheets/%s/values_append"

/* ------------------------------------------------------------------ */
/* configuration                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
	char device[128];
	int  baudrate;
	char storage[64];
	int  poll_interval;
	char webhook_url[1024];
	char webhook_template[2048];
	int  bitable_enable;
	char app_id[128];
	char app_secret[128];
	char app_token[128];
	char table_id[128];
	char lock_dir[256];
} conf_t;

static void conf_init(conf_t *c)
{
	memset(c, 0, sizeof(*c));
	snprintf(c->device, sizeof(c->device), "%s", DEFAULT_DEVICE);
	c->baudrate = DEFAULT_BAUD;
	c->poll_interval = DEFAULT_POLL;
	snprintf(c->webhook_template, sizeof(c->webhook_template), "%s", DEFAULT_TEMPLATE);
	snprintf(c->lock_dir, sizeof(c->lock_dir), "%s", DEFAULT_LOCK_DIR);
}

static char *trim(char *s)
{
	char *end;
	while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')
		s++;
	end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' ||
				end[-1] == '\r' || end[-1] == '\n'))
		*--end = '\0';
	return s;
}

static void set_conf_value(conf_t *c, const char *key, const char *val)
{
	size_t vlen = strlen(val);
	/* strip matching quotes */
	if (vlen >= 2 && ((val[0] == '"' && val[vlen - 1] == '"') ||
				(val[0] == '\'' && val[vlen - 1] == '\''))) {
		static char unq[2048];
		snprintf(unq, sizeof(unq), "%.*s", (int)(vlen - 2), val + 1);
		val = unq;
	}

#define SET(field) snprintf(c->field, sizeof(c->field), "%s", val)
	if (!strcmp(key, "DEVICE")) SET(device);
	else if (!strcmp(key, "STORAGE")) SET(storage);
	else if (!strcmp(key, "WEBHOOK_URL")) SET(webhook_url);
	else if (!strcmp(key, "WEBHOOK_BODY_TEMPLATE")) SET(webhook_template);
	else if (!strcmp(key, "APP_ID")) SET(app_id);
	else if (!strcmp(key, "APP_SECRET")) SET(app_secret);
	else if (!strcmp(key, "APP_TOKEN")) SET(app_token);
	else if (!strcmp(key, "TABLE_ID")) SET(table_id);
	else if (!strcmp(key, "LOCK_DIR")) SET(lock_dir);
	else if (!strcmp(key, "BAUDRATE")) c->baudrate = atoi(val);
	else if (!strcmp(key, "POLL_INTERVAL")) {
		int n = atoi(val);
		if (n >= 1 && n <= 3600)
			c->poll_interval = n;
	} else if (!strcmp(key, "BITABLE_ENABLE")) {
		c->bitable_enable = (!strcmp(val, "1") || !strcasecmp(val, "true") ||
					!strcasecmp(val, "yes"));
	}
#undef SET
}

static int conf_load(const char *path, conf_t *c)
{
	FILE *f = fopen(path, "r");
	char line[4096];

	if (!f) {
		syslog(LOG_ERR, "cannot read config %s: %s", path, strerror(errno));
		fprintf(stderr, "cannot read config %s: %s\n", path, strerror(errno));
		return -1;
	}
	while (fgets(line, sizeof(line), f)) {
		char *p = trim(line);
		char *eq;
		if (!*p || *p == '#' || *p == ';')
			continue;
		eq = strchr(p, '=');
		if (!eq)
			continue;
		*eq = '\0';
		set_conf_value(c, trim(p), trim(eq + 1));
	}
	fclose(f);

	if (c->bitable_enable &&
			(!*c->app_id || !*c->app_secret || !*c->app_token || !*c->table_id)) {
		syslog(LOG_ERR, "BITABLE_ENABLE=1 but Feishu credentials incomplete");
		fprintf(stderr, "BITABLE_ENABLE=1 but Feishu credentials incomplete\n");
		return -1;
	}
	if (!*c->webhook_url && !c->bitable_enable) {
		syslog(LOG_ERR, "neither WEBHOOK_URL nor BITABLE_ENABLE configured");
		fprintf(stderr, "neither WEBHOOK_URL nor BITABLE_ENABLE configured\n");
		return -1;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* signals, lock, logging                                               */
/* ------------------------------------------------------------------ */

static volatile sig_atomic_t g_stop = 0;
static volatile sig_atomic_t g_alarm_active = 0;
static sigjmp_buf g_alarm_jmp;
static char g_lock_dir[256] = "";
static char g_lock_pid[320] = "";

static void on_stop(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void on_alarm(int sig)
{
	(void)sig;
	if (g_alarm_active) {
		g_alarm_active = 0;
		siglongjmp(g_alarm_jmp, 1);
	}
}

static void lock_release(void)
{
	if (*g_lock_dir) {
		unlink(g_lock_pid);
		rmdir(g_lock_dir);
		g_lock_dir[0] = '\0';
	}
}

/* 0 = acquired, 1 = another live instance, -1 = error */
static int lock_acquire(const char *dir)
{
	FILE *f;
	int pid = 0;

	if (mkdir(dir, 0700) == 0)
		goto write_pid;
	if (errno != EEXIST)
		return -1;

	snprintf(g_lock_pid, sizeof(g_lock_pid), "%s/pid", dir);
	f = fopen(g_lock_pid, "r");
	if (f) {
		if (fscanf(f, "%d", &pid) == 1 && pid > 0 && kill(pid, 0) == 0) {
			fclose(f);
			return 1;
		}
		fclose(f);
	}
	/* stale lock from a dead process */
	unlink(g_lock_pid);
	rmdir(dir);
	if (mkdir(dir, 0700) != 0)
		return 1;

write_pid:
	snprintf(g_lock_dir, sizeof(g_lock_dir), "%s", dir);
	snprintf(g_lock_pid, sizeof(g_lock_pid), "%s/pid", dir);
	f = fopen(g_lock_pid, "w");
	if (f) {
		fprintf(f, "%d\n", (int)getpid());
		fclose(f);
	}
	return 0;
}

static void log_msg(int priority, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	vsyslog(priority, fmt, ap);
	va_end(ap);
}

static void interruptible_sleep(int seconds)
{
	while (seconds > 0 && !g_stop) {
		sleep(1);
		seconds--;
	}
}

/* ------------------------------------------------------------------ */
/* guarded serial commands (recover from modem timeouts)                */
/* ------------------------------------------------------------------ */

static void flush_serial(void)
{
	if (smsmo_pfi)
		tcflush(fileno(smsmo_pfi), TCIOFLUSH);
}

static int status_guarded(FILE *out)
{
	if (sigsetjmp(g_alarm_jmp, 1) == 0) {
		g_alarm_active = 1;
		smsmo_cmd_status(out);
		alarm(0);
		g_alarm_active = 0;
		return 0;
	}
	alarm(0);
	g_alarm_active = 0;
	flush_serial();
	return -1;
}

static int recv_guarded(FILE *out)
{
	if (sigsetjmp(g_alarm_jmp, 1) == 0) {
		g_alarm_active = 1;
		smsmo_cmd_recv(out, 1, 0);
		alarm(0);
		g_alarm_active = 0;
		return 0;
	}
	alarm(0);
	g_alarm_active = 0;
	flush_serial();
	return -1;
}

static int delete_guarded(const char *idx)
{
	FILE *sink = tmpfile();
	int rc;
	if (!sink)
		return -1;
	if (sigsetjmp(g_alarm_jmp, 1) == 0) {
		g_alarm_active = 1;
		smsmo_cmd_delete(sink, idx);
		alarm(0);
		g_alarm_active = 0;
		rc = 0;
	} else {
		alarm(0);
		g_alarm_active = 0;
		flush_serial();
		rc = -1;
	}
	fclose(sink);
	return rc;
}

/* ------------------------------------------------------------------ */
/* minimal JSON parsing for sms_tool -j output                          */
/* ------------------------------------------------------------------ */

typedef struct {
	int index;
	char sender[64];
	char timestamp[64];
	int reference;
	int part;
	int total;
	char *content;   /* JSON-escaped fragment, already decoded by sms_tool */
} sms_msg_t;

typedef struct {
	sms_msg_t *v;
	int n, cap;
} sms_list_t;

static int grow(void **arr, int *cap, int need, size_t elem)
{
	if (need <= *cap)
		return 0;
	int newcap = *cap ? *cap * 2 : 8;
	while (newcap < need)
		newcap *= 2;
	void *p = realloc(*arr, (size_t)newcap * elem);
	if (!p)
		return -1;
	*arr = p;
	*cap = newcap;
	return 0;
}

/* Find the closing brace of an object, ignoring braces inside strings. */
static const char *find_obj_end(const char *p)
{
	int in_str = 0, esc = 0;
	for (; *p; p++) {
		if (esc) { esc = 0; continue; }
		if (*p == '\\') { if (in_str) esc = 1; continue; }
		if (*p == '"') { in_str = !in_str; continue; }
		if (*p == '}' && !in_str)
			return p;
	}
	return NULL;
}

/*
 * Extract a field value into `buf`. Escaped characters in string values are
 * kept verbatim (they are already valid JSON fragments produced by sms_tool).
 * Returns 1 for a string value, 0 for a number, -1 when not found.
 */
static int json_field(const char *obj, const char *key, char *buf, size_t bufsz)
{
	char pat[80];
	const char *p;
	size_t i = 0;
	int is_string;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(obj, pat);
	if (!p)
		return -1;
	p += strlen(pat);
	while (*p == ' ' || *p == '\t')
		p++;

	if (*p == '"') {
		is_string = 1;
		p++;
		while (*p && i + 1 < bufsz) {
			if (*p == '\\' && p[1]) {
				buf[i++] = *p++;
				buf[i++] = *p++;
				continue;
			}
			if (*p == '"')
				break;
			buf[i++] = *p++;
		}
	} else {
		is_string = 0;
		while (*p && *p != ',' && *p != '}' && i + 1 < bufsz)
			buf[i++] = *p++;
	}
	buf[i] = '\0';
	return is_string;
}

static void msgs_free(sms_list_t *list)
{
	for (int i = 0; i < list->n; i++)
		free(list->v[i].content);
	free(list->v);
	memset(list, 0, sizeof(*list));
}

static int parse_recv_json(const char *json, sms_list_t *out)
{
	const char *p = strstr(json, "\"msg\":[");
	char val[8192];

	if (!p)
		return -1;
	p += strlen("\"msg\":[");

	while (*p && *p != ']') {
		const char *end;
		char *obj;
		sms_msg_t m;

		while (*p == ',' || *p == ' ' || *p == '\n' || *p == '\r')
			p++;
		if (*p != '{')
			break;
		end = find_obj_end(p);
		if (!end)
			break;
		obj = malloc((size_t)(end - p + 2));
		if (!obj)
			return -1;
		memcpy(obj, p, (size_t)(end - p + 1));
		obj[end - p + 1] = '\0';
		p = end + 1;

		memset(&m, 0, sizeof(m));
		if (json_field(obj, "index", val, sizeof(val)) >= 0)
			m.index = atoi(val);
		if (json_field(obj, "sender", val, sizeof(val)) >= 0)
			snprintf(m.sender, sizeof(m.sender), "%s", val);
		if (json_field(obj, "timestamp", val, sizeof(val)) >= 0)
			snprintf(m.timestamp, sizeof(m.timestamp), "%s", val);
		if (json_field(obj, "reference", val, sizeof(val)) >= 0)
			m.reference = atoi(val);
		if (json_field(obj, "part", val, sizeof(val)) >= 0)
			m.part = atoi(val);
		if (json_field(obj, "total", val, sizeof(val)) >= 0)
			m.total = atoi(val);
		if (json_field(obj, "content", val, sizeof(val)) >= 0)
			m.content = strdup(val);
		free(obj);

		if (!m.content)
			m.content = strdup("");
		if (grow((void **)&out->v, &out->cap, out->n + 1, sizeof(*out->v)) < 0) {
			free(m.content);
			return -1;
		}
		out->v[out->n++] = m;
	}
	return 0;
}

/* ------------------------------------------------------------------ */
/* multipart grouping                                                   */
/* ------------------------------------------------------------------ */

typedef struct {
	char key[128];
	char sender[64];
	char timestamp[64];
	int total;
	char **parts;     /* parts[i] for segment i+1, pre-escaped content */
	int *indexes;
	int n_indexes;
	int index_cap;
} sms_group_t;

typedef struct {
	sms_group_t *v;
	int n, cap;
} group_list_t;

static void groups_free(group_list_t *list)
{
	for (int i = 0; i < list->n; i++) {
		for (int j = 0; j < list->v[i].total; j++)
			free(list->v[i].parts[j]);
		free(list->v[i].parts);
		free(list->v[i].indexes);
	}
	free(list->v);
	memset(list, 0, sizeof(*list));
}

static sms_group_t *group_find(group_list_t *list, const char *key)
{
	for (int i = 0; i < list->n; i++)
		if (!strcmp(list->v[i].key, key))
			return &list->v[i];
	return NULL;
}

static int group_add(group_list_t *list, const sms_msg_t *m)
{
	char key[128];
	sms_group_t *g;

	snprintf(key, sizeof(key), "%s|%d", m->sender, m->reference);
	g = group_find(list, key);
	if (!g) {
		if (grow((void **)&list->v, &list->cap, list->n + 1, sizeof(*list->v)) < 0)
			return -1;
		g = &list->v[list->n++];
		memset(g, 0, sizeof(*g));
		snprintf(g->key, sizeof(g->key), "%s", key);
		snprintf(g->sender, sizeof(g->sender), "%s", m->sender);
		snprintf(g->timestamp, sizeof(g->timestamp), "%s", m->timestamp);
		g->total = m->total;
		g->parts = calloc((size_t)m->total, sizeof(char *));
		if (!g->parts)
			return -1;
	}
	if (m->part < 1 || m->part > g->total)
		return -1;

	/* Duplicate segment: keep the first copy. */
	if (!g->parts[m->part - 1])
		g->parts[m->part - 1] = strdup(m->content);
	if (g->n_indexes >= g->index_cap) {
		int newcap = g->index_cap ? g->index_cap * 2 : 4;
		int *p = realloc(g->indexes, (size_t)newcap * sizeof(int));
		if (!p)
			return -1;
		g->indexes = p;
		g->index_cap = newcap;
	}
	g->indexes[g->n_indexes++] = m->index;
	return 0;
}

/* ------------------------------------------------------------------ */
/* HTTP delivery via libcurl                                            */
/* ------------------------------------------------------------------ */

typedef struct {
	char *data;
	size_t len;
} http_resp_t;

static size_t http_write_cb(void *ptr, size_t size, size_t nmemb, void *userdata)
{
	size_t n = size * nmemb;
	http_resp_t *r = userdata;
	char *tmp = realloc(r->data, r->len + n + 1);
	if (!tmp)
		return 0;
	r->data = tmp;
	memcpy(r->data + r->len, ptr, n);
	r->len += n;
	r->data[r->len] = '\0';
	return n;
}

static int http_post(const char *url, const char *body, const char *bearer,
			http_resp_t *resp)
{
	CURL *curl = curl_easy_init();
	struct curl_slist *headers = NULL;
	char authhdr[2048];
	CURLcode rc;
	long http_code = 0;

	if (!curl)
		return -1;
	headers = curl_slist_append(headers, "Content-Type: application/json; charset=utf-8");
	if (bearer && *bearer) {
		snprintf(authhdr, sizeof(authhdr), "Authorization: Bearer %s", bearer);
		headers = curl_slist_append(headers, authhdr);
	}
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)strlen(body));
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, http_write_cb);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, resp);

	rc = curl_easy_perform(curl);
	curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
	curl_slist_free_all(headers);
	curl_easy_cleanup(curl);

	if (rc != CURLE_OK) {
		log_msg(LOG_ERR, "curl %s: %s", url, curl_easy_strerror(rc));
		return -1;
	}
	if (http_code < 200 || http_code >= 300) {
		log_msg(LOG_ERR, "curl %s: HTTP %ld", url, http_code);
		return -1;
	}
	return 0;
}

static int resp_code_ok(const http_resp_t *r)
{
	const char *p;
	if (!r->data)
		return 0;
	/* Generic webhooks that do not return a code are judged by HTTP status. */
	p = strstr(r->data, "\"code\":");
	if (!p)
		return 1;
	p += strlen("\"code\":");
	while (*p == ' ')
		p++;
	return strtol(p, NULL, 10) == 0;
}

static void resp_free(http_resp_t *r)
{
	free(r->data);
	r->data = NULL;
	r->len = 0;
}

static int json_extract_string(const char *json, const char *key,
			char *out, size_t outsz)
{
	char pat[80];
	const char *p;
	size_t i = 0;

	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	p = strstr(json, pat);
	if (!p)
		return -1;
	p += strlen(pat);
	while (*p && *p != '"' && i + 1 < outsz)
		out[i++] = *p++;
	out[i] = '\0';
	return *p == '"' ? 0 : -1;
}

static int feishu_token(const conf_t *c, char *token, size_t tokensz)
{
	char body[1024];
	http_resp_t resp = {0};
	int rc;

	snprintf(body, sizeof(body), "{\"app_id\":\"%s\",\"app_secret\":\"%s\"}",
			c->app_id, c->app_secret);
	rc = http_post(FEISHU_TOKEN_URL, body, NULL, &resp);
	if (rc == 0)
		rc = json_extract_string(resp.data ? resp.data : "", "tenant_access_token",
				token, tokensz);
	if (rc != 0)
		log_msg(LOG_ERR, "failed to obtain Feishu token: %s",
				resp.data ? resp.data : "(empty response)");
	resp_free(&resp);
	return rc;
}

/* Replace {{from}}/{{time}}/{{body}}/{{indexes}} with pre-escaped values. */
static char *render_text(const char *tpl, const char *from, const char *time,
			const char *body, const char *indexes)
{
	size_t cap = strlen(tpl) + strlen(from) + strlen(time) +
			strlen(body) + strlen(indexes) + 64;
	char *out = malloc(cap);
	const char *p;
	size_t n = 0;

	if (!out)
		return NULL;
	for (p = tpl; *p;) {
		const char *rep = NULL;
		size_t replen = 0;
		if (!strncmp(p, "{{from}}", 8)) { rep = from; replen = 8; }
		else if (!strncmp(p, "{{time}}", 8)) { rep = time; replen = 8; }
		else if (!strncmp(p, "{{body}}", 8)) { rep = body; replen = 8; }
		else if (!strncmp(p, "{{indexes}}", 11)) { rep = indexes; replen = 11; }
		if (rep) {
			size_t rlen = strlen(rep);
			if (n + rlen >= cap) { free(out); return NULL; }
			memcpy(out + n, rep, rlen);
			n += rlen;
			p += replen;
		} else {
			if (n + 1 >= cap) { free(out); return NULL; }
			out[n++] = *p++;
		}
	}
	out[n] = '\0';
	return out;
}

/*
 * Deliver one message. `from`, `time`, `body` are already JSON-escaped
 * fragments from sms_tool and must be inserted verbatim.
 * Returns 0 when at least one configured sink accepted the message.
 */
static int deliver(const conf_t *c, char *token, int *token_tried,
			const char *from, const char *time, const char *body,
			const char *indexes)
{
	int bitable_ok = 0, webhook_ok = 0;
	char *text = render_text(c->webhook_template, from, time, body, indexes);

	if (!text) {
		log_msg(LOG_ERR, "render_text: out of memory");
		return -1;
	}

	if (c->bitable_enable) {
		if (!*token && !*token_tried) {
			*token_tried = 1;
			feishu_token(c, token, 512);
		}
		if (*token) {
			char url[1024];
			char payload[16384];
			http_resp_t resp = {0};
			snprintf(url, sizeof(url), FEISHU_SHEET_URL, c->app_token);
			snprintf(payload, sizeof(payload),
				"{\"valueRange\":{\"range\":\"%s!A:D\","
				"\"values\":[[\"%s\",\"%s\",\"%s\",\"%s\"]]}}",
				c->table_id, time, from, body, indexes);
			if (http_post(url, payload, token, &resp) == 0 &&
					resp_code_ok(&resp))
				bitable_ok = 1;
			else
				log_msg(LOG_ERR, "bitable append failed: %s",
						resp.data ? resp.data : "(empty)");
			resp_free(&resp);
		}
	}

	if (*c->webhook_url) {
		char payload[16384];
		http_resp_t resp = {0};
		snprintf(payload, sizeof(payload),
			"{\"msg_type\":\"text\",\"content\":{\"text\":\"%s\"}}", text);
		if (http_post(c->webhook_url, payload, NULL, &resp) == 0 &&
				resp_code_ok(&resp))
			webhook_ok = 1;
		else
			log_msg(LOG_ERR, "webhook delivery failed: %s",
					resp.data ? resp.data : "(empty)");
		resp_free(&resp);
	}

	free(text);
	if (c->bitable_enable)
		return bitable_ok ? 0 : -1;
	return webhook_ok ? 0 : -1;
}

static void delete_indexes(const char *indexes)
{
	char buf[1024];
	char *save = NULL;
	char *tok;

	snprintf(buf, sizeof(buf), "%s", indexes);
	for (tok = strtok_r(buf, ",", &save); tok; tok = strtok_r(NULL, ",", &save)) {
		if (*tok && delete_guarded(tok) == 0)
			log_msg(LOG_INFO, "deleted SMS #%s", tok);
		else
			log_msg(LOG_ERR, "failed to delete SMS #%s", tok);
	}
}

/* ------------------------------------------------------------------ */
/* main poll cycle                                                      */
/* ------------------------------------------------------------------ */

static int sms_used(void)
{
	FILE *tmp = tmpfile();
	char line[512];
	int used = -1;

	if (!tmp)
		return -1;
	if (status_guarded(tmp) < 0) {
		fclose(tmp);
		return -1;
	}
	rewind(tmp);
	while (fgets(line, sizeof(line), tmp)) {
		char *p = strstr(line, "used:");
		if (p) {
			used = atoi(p + strlen("used:"));
			break;
		}
	}
	fclose(tmp);
	return used;
}

static void process_all(const conf_t *c)
{
	FILE *tmp = tmpfile();
	char *json = NULL;
	size_t len = 0, cap = 0;
	sms_list_t msgs = {0};
	group_list_t groups = {0};
	char token[512] = "";
	int token_tried = 0;
	char *buf = NULL;

	if (!tmp)
		return;
	if (recv_guarded(tmp) < 0) {
		log_msg(LOG_ERR, "recv failed; messages kept for retry");
		fclose(tmp);
		return;
	}
	rewind(tmp);
	for (;;) {
		if (len + 4096 >= cap) {
			char *p = realloc(json, cap + 8192);
			if (!p)
				break;
			json = p;
			cap += 8192;
		}
		size_t n = fread(json + len, 1, 4096, tmp);
		len += n;
		if (n < 4096)
			break;
	}
	if (json)
		json[len] = '\0';
	fclose(tmp);
	if (!json)
		return;

	if (parse_recv_json(json, &msgs) < 0)
		log_msg(LOG_WARNING, "could not parse recv JSON: %.200s", json);
	free(json);

	/* Single-part messages: deliver immediately. */
	buf = malloc(64);
	if (!buf) {
		groups_free(&groups);
		msgs_free(&msgs);
		return;
	}
	for (int i = 0; i < msgs.n; i++) {
		sms_msg_t *m = &msgs.v[i];
		if (m->total > 0)
			continue;
		snprintf(buf, 64, "%d", m->index);
		log_msg(LOG_INFO, "delivering SMS #%d from %s", m->index, m->sender);
		if (deliver(c, token, &token_tried, m->sender, m->timestamp,
					m->content, buf) == 0)
			delete_indexes(buf);
		else
			log_msg(LOG_ERR, "delivery failed for SMS #%d, kept for retry", m->index);
	}

	/* Multipart messages: group, then deliver complete groups. */
	for (int i = 0; i < msgs.n; i++) {
		sms_msg_t *m = &msgs.v[i];
		if (m->total <= 0)
			continue;
		if (group_add(&groups, m) < 0)
			log_msg(LOG_ERR, "invalid multipart segment in SMS #%d", m->index);
	}

	for (int i = 0; i < groups.n; i++) {
		sms_group_t *g = &groups.v[i];
		size_t need = 1;
		char *full = NULL;
		char idxbuf[1024];
		int idxlen = 0;
		int complete = 1;

		for (int j = 0; j < g->total; j++) {
			if (!g->parts[j]) { complete = 0; break; }
			need += strlen(g->parts[j]);
		}
		if (!complete) {
			log_msg(LOG_INFO, "group %s incomplete, waiting for remaining segments", g->key);
			continue;
		}

		full = malloc(need);
		if (!full)
			continue;
		full[0] = '\0';
		for (int j = 0; j < g->total; j++)
			strcat(full, g->parts[j]);

		for (int j = 0; j < g->n_indexes; j++) {
			int n = snprintf(idxbuf + idxlen, sizeof(idxbuf) - (size_t)idxlen,
					"%s%d", j ? "," : "", g->indexes[j]);
			if (n > 0 && (size_t)n < sizeof(idxbuf) - (size_t)idxlen)
				idxlen += (size_t)n;
		}

		log_msg(LOG_INFO, "delivering group %s (%d segments)", g->key, g->total);
		if (deliver(c, token, &token_tried, g->sender, g->timestamp,
					full, idxbuf) == 0)
			delete_indexes(idxbuf);
		else
			log_msg(LOG_ERR, "delivery failed for group %s, kept for retry", g->key);
		free(full);
	}

	free(buf);
	groups_free(&groups);
	msgs_free(&msgs);
}

int smsmo_monitor(int baudrate, const char *conffile)
{
	conf_t conf;
	int lock_rc;
	int used;

	conf_init(&conf);
	if (!conffile)
		conffile = DEFAULT_CONF;
	if (conf_load(conffile, &conf) < 0)
		return 1;

	/* -d on the command line overrides DEVICE from the config file. */
	if (strcmp(smsmo_dev, DEFAULT_DEVICE))
		snprintf(conf.device, sizeof(conf.device), "%s", smsmo_dev);

	openlog("smsmo", LOG_PID | LOG_PERROR, LOG_DAEMON);
	log_msg(LOG_INFO, "monitor starting: device=%s baud=%d interval=%ds conf=%s",
			conf.device, baudrate ? baudrate : conf.baudrate,
			conf.poll_interval, conffile);

	lock_rc = lock_acquire(conf.lock_dir);
	if (lock_rc < 0) {
		log_msg(LOG_ERR, "cannot create lock %s: %s", conf.lock_dir, strerror(errno));
		return 1;
	}
	if (lock_rc == 1) {
		log_msg(LOG_INFO, "another smsmo instance is running, exiting");
		return 0;
	}
	atexit(lock_release);

	signal(SIGINT, on_stop);
	signal(SIGTERM, on_stop);
	signal(SIGALRM, on_alarm);

	smsmo_dev = conf.device;
	smsmo_storage = conf.storage;
	if (smsmo_serial_open(baudrate ? baudrate : conf.baudrate) < 0) {
		log_msg(LOG_ERR, "cannot open serial device %s", conf.device);
		return 1;
	}

	while (!g_stop) {
		used = sms_used();
		if (used < 0) {
			log_msg(LOG_WARNING, "cannot read modem status; retrying in %ds",
					conf.poll_interval);
		} else if (used > 0) {
			log_msg(LOG_INFO, "%d SMS in modem, processing", used);
			process_all(&conf);
		}
		interruptible_sleep(conf.poll_interval);
	}

	smsmo_serial_close();
	log_msg(LOG_INFO, "monitor stopped");
	closelog();
	return 0;
}

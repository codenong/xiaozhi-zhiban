/**
 * @file music_player.c
 * @brief 轻量流式 MP3 音乐播放器（HTTP/HTTPS + minimp3 + audio_track）
 *
 * 特性：
 * - 纯 C 定点 minimp3 解码，零外部进程开销
 * - 支持 http:// 与 https://（基于 tls_transport），支持 301/302 重定向与 chunked 传输
 * - 支持 Range 断点续播（pause / resume）
 * - 支持 defer_start（TTS 播报结束后自动起播）与唤醒打断自动暂停
 */

#include "music_player.h"
#include "tls_transport.h"
#include "reverse/audio_service_api.h"
#include "xiaozhi_config.h"
#include "plog.h"

#define MINIMP3_ONLY_MP3
#define MINIMP3_NO_SIMD
#define MINIMP3_IMPLEMENTATION
#include "minimp3.h"
#include "neaacdec.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <time.h>
#include <pthread.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/statvfs.h>
#include <arpa/inet.h>

#define MP_URL_MAX          1536
#define MP_HOST_MAX         256
#define MP_PATH_MAX         1280
#define MP_TITLE_MAX        256
#define MP_MAX_REDIRECTS    5
#define MP_IN_BUF_SIZE      (32 * 1024)
#define MP_READ_CHUNK_SIZE       (8 * 1024)
#define MP_MAX_CACHE_BYTES       (20ULL * 1024 * 1024) /* 单文件最大缓存/上传 20MB */
#define MP_MIN_CACHE_FREE_BYTES  (5ULL * 1024 * 1024)  /* 缓存目录最少保留 5MB 可用空间 */
#define MP_S32_BUF_SAMPLES  1152

typedef struct {
    bool use_ssl;
    tls_transport_t tls;
    int sockfd;
    bool connected;
} mp_conn_t;

typedef struct {
    uint32_t first_chunk;
    uint32_t samples_per_chunk;
} m4a_stsc_t;

typedef struct {
    uint8_t asc[32];
    int asc_len;
    uint32_t uniform_sample_size;
    uint32_t sample_count;
    uint32_t *sample_sizes;
    uint32_t chunk_count;
    uint64_t *chunk_offsets;
    uint32_t stsc_count;
    m4a_stsc_t *stsc;
    /* 顺序读取游标 */
    uint32_t cur_sample;
    uint32_t cur_chunk;
    uint32_t cur_chunk_start_sample;
    uint32_t cur_stsc_idx;
    uint64_t cur_chunk_offset;
} m4a_track_t;

typedef enum {
    MP_FMT_UNKNOWN = 0,
    MP_FMT_MP3,
    MP_FMT_M4A
} mp_format_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_t thread;
    bool thread_running;
    bool initialized;

    music_state_t state;
    bool stop_req;
    bool pause_req;
    bool defer_start;
    bool natural_end;
    uint64_t duck_until_ms;
    bool resume_after_tts;

    char url[MP_URL_MAX];
    char title[MP_TITLE_MAX];
    char upload_url[MP_URL_MAX];
    char mime_type[64];
    uint64_t min_upload_bytes;
    mp_format_t format;
    m4a_track_t *m4a_resume_trk;
    uint32_t m4a_resume_sample;
    uint64_t resume_bytes;
    uint64_t played_ms;
    int sample_rate;
} mp_ctx_t;

typedef struct {
    char upload_url[MP_URL_MAX];
    char file_path[256];
    char content_type[64];
    uint64_t file_size;
} mp_upload_task_t;

static mp_ctx_t g_mp;

/* ---- URL 解析 ---- */

static int mp_parse_url(const char *url, bool *use_ssl, char *host, size_t host_sz,
                        int *port, char *path, size_t path_sz)
{
    if (!url || !use_ssl || !host || !port || !path)
        return -1;

    const char *p = url;
    if (strncasecmp(p, "https://", 8) == 0) {
        *use_ssl = true;
        *port = 443;
        p += 8;
    } else if (strncasecmp(p, "http://", 7) == 0) {
        *use_ssl = false;
        *port = 80;
        p += 7;
    } else {
        return -1;
    }

    const char *slash = strchr(p, '/');
    const char *colon = strchr(p, ':');

    if (colon && (!slash || colon < slash)) {
        size_t hlen = (size_t)(colon - p);
        if (hlen == 0 || hlen >= host_sz)
            return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        *port = atoi(colon + 1);
        if (*port <= 0 || *port > 65535)
            return -1;
        p = slash ? slash : (p + strlen(p));
    } else if (slash) {
        size_t hlen = (size_t)(slash - p);
        if (hlen == 0 || hlen >= host_sz)
            return -1;
        memcpy(host, p, hlen);
        host[hlen] = '\0';
        p = slash;
    } else {
        if (strlen(p) == 0 || strlen(p) >= host_sz)
            return -1;
        strcpy(host, p);
        p += strlen(p);
    }

    if (*p) {
        if (strlen(p) >= path_sz)
            return -1;
        strcpy(path, p);
    } else {
        strcpy(path, "/");
    }
    return 0;
}

static void mp_resolve_redirect(const char *base_url, const char *location, char *out, size_t out_sz)
{
    if (strncasecmp(location, "http://", 7) == 0 || strncasecmp(location, "https://", 8) == 0) {
        snprintf(out, out_sz, "%s", location);
        return;
    }
    bool ssl = false;
    char host[MP_HOST_MAX];
    int port = 80;
    char path[MP_PATH_MAX];
    if (mp_parse_url(base_url, &ssl, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        snprintf(out, out_sz, "%s", location);
        return;
    }
    const char *scheme = ssl ? "https" : "http";
    if ((ssl && port == 443) || (!ssl && port == 80)) {
        snprintf(out, out_sz, "%s://%s%s%s", scheme, host,
                 location[0] == '/' ? "" : "/", location);
    } else {
        snprintf(out, out_sz, "%s://%s:%d%s%s", scheme, host, port,
                 location[0] == '/' ? "" : "/", location);
    }
}

/* ---- HTTP/HTTPS 统一连接封装 ---- */

static int plain_tcp_connect(const char *host, int port)
{
    struct addrinfo hints, *res = NULL, *rp = NULL;
    char port_str[16];
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port_str, sizeof(port_str), "%d", port);

    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res)
        return -1;

    int sock = -1;
    for (rp = res; rp != NULL; rp = rp->ai_next) {
        sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sock < 0)
            continue;

        int flags = fcntl(sock, F_GETFL, 0);
        fcntl(sock, F_SETFL, flags | O_NONBLOCK);

        int r = connect(sock, rp->ai_addr, rp->ai_addrlen);
        if (r == 0) {
            fcntl(sock, F_SETFL, flags);
            break;
        }
        if (errno == EINPROGRESS) {
            struct pollfd pfd = { .fd = sock, .events = POLLOUT };
            int pr = poll(&pfd, 1, 8000);
            if (pr > 0) {
                int so_err = 0;
                socklen_t slen = sizeof(so_err);
                if (getsockopt(sock, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                    fcntl(sock, F_SETFL, flags);
                    break;
                }
            }
        }
        close(sock);
        sock = -1;
    }
    freeaddrinfo(res);

    if (sock >= 0) {
        struct timeval tv = { .tv_sec = 8, .tv_usec = 0 };
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return sock;
}

static int mp_conn_open(mp_conn_t *c, bool use_ssl, const char *host, int port)
{
    memset(c, 0, sizeof(*c));
    c->use_ssl = use_ssl;
    c->sockfd = -1;

    if (use_ssl) {
        if (tls_transport_init(&c->tls) != 0)
            return -1;
        if (tls_transport_connect(&c->tls, host, port) != 0) {
            tls_transport_destroy(&c->tls);
            return -1;
        }
        c->connected = true;
        return 0;
    } else {
        c->sockfd = plain_tcp_connect(host, port);
        if (c->sockfd < 0)
            return -1;
        c->connected = true;
        return 0;
    }
}

static void mp_conn_close(mp_conn_t *c)
{
    if (!c->connected)
        return;
    if (c->use_ssl) {
        tls_transport_disconnect(&c->tls);
        tls_transport_destroy(&c->tls);
    } else if (c->sockfd >= 0) {
        close(c->sockfd);
        c->sockfd = -1;
    }
    c->connected = false;
}

static int mp_conn_write(mp_conn_t *c, const void *buf, size_t len)
{
    if (!c->connected)
        return -1;
    if (c->use_ssl) {
        return tls_transport_write(&c->tls, (const uint8_t *)buf, len);
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(c->sockfd, (const char *)buf + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        sent += (size_t)n;
    }
    return (int)sent;
}

static int mp_conn_read(mp_conn_t *c, uint8_t *buf, size_t max_len)
{
    if (!c->connected)
        return -1;
    if (c->use_ssl) {
        int pr = tls_transport_poll(&c->tls, 300);
        if (pr < 0)
            return -1;
        if (pr == 0)
            return -2; /* timeout */
        int r = tls_transport_read(&c->tls, buf, max_len);
        if (r == -2)
            return -2;
        return r;
    } else {
        struct pollfd pfd = { .fd = c->sockfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 300);
        if (pr < 0)
            return (errno == EINTR) ? -2 : -1;
        if (pr == 0)
            return -2;
        ssize_t r = recv(c->sockfd, buf, max_len, 0);
        if (r < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return -2;
            return -1;
        }
        return (int)r;
    }
}

/* ---- HTTP 响应头与流式读取 ---- */

typedef struct {
    mp_conn_t conn;
    int status_code;
    bool chunked;
    int64_t content_length;
    int64_t body_read;
    int64_t chunk_rem;
    bool chunk_eof;
    char location[MP_URL_MAX];

    uint8_t pre_buf[4096];
    size_t pre_len;
    size_t pre_pos;
} mp_http_stream_t;

static int parse_http_headers(const char *hdr, mp_http_stream_t *st)
{
    if (sscanf(hdr, "HTTP/%*d.%*d %d", &st->status_code) != 1)
        return -1;

    st->content_length = -1;
    st->chunked = false;
    st->location[0] = '\0';

    const char *line = hdr;
    while (line && *line) {
        const char *eol = strstr(line, "\r\n");
        size_t llen = eol ? (size_t)(eol - line) : strlen(line);
        if (llen > 9 && strncasecmp(line, "Location:", 9) == 0) {
            const char *v = line + 9;
            while (*v == ' ' || *v == '\t')
                v++;
            size_t vlen = (size_t)(line + llen - v);
            if (vlen >= sizeof(st->location))
                vlen = sizeof(st->location) - 1;
            memcpy(st->location, v, vlen);
            st->location[vlen] = '\0';
        } else if (llen > 15 && strncasecmp(line, "Content-Length:", 15) == 0) {
            st->content_length = strtoll(line + 15, NULL, 10);
        } else if (llen > 18 && strncasecmp(line, "Transfer-Encoding:", 18) == 0) {
            if (strncasecmp(line + 18, " chunked", 8) == 0 || strcasestr(line, "chunked"))
                st->chunked = true;
        }
        if (!eol)
            break;
        line = eol + 2;
    }
    return 0;
}

static bool should_abort_now(void)
{
    bool ab = false;
    pthread_mutex_lock(&g_mp.lock);
    ab = g_mp.stop_req || g_mp.pause_req;
    pthread_mutex_unlock(&g_mp.lock);
    return ab;
}

static int mp_stream_open(mp_http_stream_t *st, const char *initial_url, uint64_t range_offset)
{
    char cur_url[MP_URL_MAX];
    snprintf(cur_url, sizeof(cur_url), "%s", initial_url);

    for (int hop = 0; hop <= MP_MAX_REDIRECTS; hop++) {
        if (should_abort_now())
            return -1;

        bool use_ssl = false;
        char host[MP_HOST_MAX];
        int port = 80;
        char path[MP_PATH_MAX];
        if (mp_parse_url(cur_url, &use_ssl, host, sizeof(host), &port, path, sizeof(path)) != 0) {
            PLOG_E("MUSIC", "URL 解析失败: %s", cur_url);
            return -1;
        }

        memset(st, 0, sizeof(*st));
        if (mp_conn_open(&st->conn, use_ssl, host, port) != 0) {
            PLOG_E("MUSIC", "连接失败: %s:%d", host, port);
            return -1;
        }

        char req[2560];
        char range_hdr[64] = "";
        if (range_offset > 0) {
            snprintf(range_hdr, sizeof(range_hdr), "Range: bytes=%llu-\r\n",
                     (unsigned long long)range_offset);
        }
        int rlen = snprintf(req, sizeof(req),
                            "GET %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: Mozilla/5.0 xiaozhi-zhiban/1.0\r\n"
                            "Accept: */*\r\n"
                            "%s"
                            "Connection: close\r\n\r\n",
                            path, host, range_hdr);
        if (rlen <= 0 || rlen >= (int)sizeof(req) || mp_conn_write(&st->conn, req, (size_t)rlen) < 0) {
            mp_conn_close(&st->conn);
            return -1;
        }

        char hdr_buf[4096];
        size_t hdr_len = 0;
        char *hdr_end = NULL;
        int timeout_loops = 0;

        while (!hdr_end && hdr_len < sizeof(hdr_buf) - 1) {
            if (should_abort_now()) {
                mp_conn_close(&st->conn);
                return -1;
            }
            int n = mp_conn_read(&st->conn, (uint8_t *)hdr_buf + hdr_len, sizeof(hdr_buf) - 1 - hdr_len);
            if (n == -2) {
                if (++timeout_loops > 30) {
                    mp_conn_close(&st->conn);
                    return -1;
                }
                continue;
            }
            if (n <= 0) {
                mp_conn_close(&st->conn);
                return -1;
            }
            timeout_loops = 0;
            hdr_len += (size_t)n;
            hdr_buf[hdr_len] = '\0';
            hdr_end = strstr(hdr_buf, "\r\n\r\n");
        }

        if (!hdr_end) {
            mp_conn_close(&st->conn);
            return -1;
        }

        *hdr_end = '\0';
        if (parse_http_headers(hdr_buf, st) != 0) {
            mp_conn_close(&st->conn);
            return -1;
        }

        if ((st->status_code == 301 || st->status_code == 302 ||
             st->status_code == 303 || st->status_code == 307 || st->status_code == 308) &&
            st->location[0]) {
            char next_url[MP_URL_MAX];
            mp_resolve_redirect(cur_url, st->location, next_url, sizeof(next_url));
            PLOG_I("MUSIC", "HTTP %d 重定向 -> %s", st->status_code, next_url);
            snprintf(cur_url, sizeof(cur_url), "%s", next_url);
            mp_conn_close(&st->conn);
            continue;
        }

        if (st->status_code != 200 && st->status_code != 206) {
            PLOG_W("MUSIC", "HTTP 状态异常: %d", st->status_code);
            mp_conn_close(&st->conn);
            return -1;
        }

        size_t body_off = (size_t)(hdr_end - hdr_buf) + 4;
        size_t extra = hdr_len - body_off;
        if (extra > sizeof(st->pre_buf))
            extra = sizeof(st->pre_buf);
        if (extra > 0) {
            memcpy(st->pre_buf, hdr_buf + body_off, extra);
            st->pre_len = extra;
            st->pre_pos = 0;
        }

        PLOG_I("MUSIC", "流已就绪: HTTP %d, cl=%lld, chunked=%d, range=%llu",
               st->status_code, (long long)st->content_length, st->chunked ? 1 : 0,
               (unsigned long long)range_offset);
        return 0;
    }

    PLOG_W("MUSIC", "重定向次数过多");
    return -1;
}

static int raw_read_byte(mp_http_stream_t *st, uint8_t *out)
{
    if (st->pre_pos < st->pre_len) {
        *out = st->pre_buf[st->pre_pos++];
        return 1;
    }
    int timeout_loops = 0;
    while (!should_abort_now()) {
        int n = mp_conn_read(&st->conn, st->pre_buf, sizeof(st->pre_buf));
        if (n == -2) {
            if (++timeout_loops > 30)
                return -1;
            continue;
        }
        if (n <= 0)
            return n; /* 0=EOF, <0=err */
        st->pre_len = (size_t)n;
        st->pre_pos = 1;
        *out = st->pre_buf[0];
        return 1;
    }
    return -1;
}

static int raw_read_chunk(mp_http_stream_t *st, uint8_t *buf, size_t max_len)
{
    if (st->pre_pos < st->pre_len) {
        size_t avail = st->pre_len - st->pre_pos;
        if (avail > max_len)
            avail = max_len;
        memcpy(buf, st->pre_buf + st->pre_pos, avail);
        st->pre_pos += avail;
        return (int)avail;
    }
    int timeout_loops = 0;
    while (!should_abort_now()) {
        int n = mp_conn_read(&st->conn, buf, max_len);
        if (n == -2) {
            if (++timeout_loops > 30)
                return -1;
            continue;
        }
        return n;
    }
    return -1;
}

static int mp_stream_read(mp_http_stream_t *st, uint8_t *buf, size_t max_len)
{
    if (!st->chunked) {
        if (st->content_length >= 0 && st->body_read >= st->content_length)
            return 0;
        size_t want = max_len;
        if (st->content_length >= 0) {
            int64_t rem = st->content_length - st->body_read;
            if ((int64_t)want > rem)
                want = (size_t)rem;
        }
        int n = raw_read_chunk(st, buf, want);
        if (n > 0)
            st->body_read += n;
        return n;
    }

    if (st->chunk_eof)
        return 0;

    if (st->chunk_rem == 0) {
        char line[64];
        size_t li = 0;
        while (li < sizeof(line) - 1) {
            uint8_t ch;
            int r = raw_read_byte(st, &ch);
            if (r <= 0)
                return r;
            if (ch == '\n')
                break;
            if (ch != '\r')
                line[li++] = (char)ch;
        }
        line[li] = '\0';
        if (li == 0) {
            /* 跳过上一个 chunk 结尾的空行后再读 size */
            while (li < sizeof(line) - 1) {
                uint8_t ch;
                int r = raw_read_byte(st, &ch);
                if (r <= 0)
                    return r;
                if (ch == '\n')
                    break;
                if (ch != '\r')
                    line[li++] = (char)ch;
            }
            line[li] = '\0';
        }
        long csz = strtol(line, NULL, 16);
        if (csz <= 0) {
            st->chunk_eof = true;
            return 0;
        }
        st->chunk_rem = csz;
    }

    size_t want = max_len;
    if ((int64_t)want > st->chunk_rem)
        want = (size_t)st->chunk_rem;
    int n = raw_read_chunk(st, buf, want);
    if (n > 0) {
        st->chunk_rem -= n;
        st->body_read += n;
        if (st->chunk_rem == 0) {
            uint8_t crlf;
            raw_read_byte(st, &crlf);
            if (crlf == '\r')
                raw_read_byte(st, &crlf);
        }
    }
    return n;
}

static uint64_t mp_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

/* ---- 后台音频缓存上传 ---- */

static void mp_get_cache_dir(char *dir, size_t sz)
{
    if (access("/mnt/udisk", W_OK) == 0)
        snprintf(dir, sz, "/mnt/udisk");
    else
        snprintf(dir, sz, "/var/upgrade");
}

static uint64_t mp_dir_free_bytes(const char *dir)
{
    struct statvfs sv;
    if (statvfs(dir, &sv) != 0)
        return 0;
    return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}

static void mp_cache_abort(FILE **cache_fp, const char *cache_path, bool *cache_err)
{
    if (cache_fp && *cache_fp) {
        fclose(*cache_fp);
        *cache_fp = NULL;
    }
    if (cache_path && cache_path[0])
        unlink(cache_path);
    if (cache_err)
        *cache_err = true;
}

static void mp_detect_content_type(const char *mime_type, const char *url, char *out, size_t out_sz)
{
    if (mime_type && mime_type[0]) {
        if (strcasestr(mime_type, "mp4") || strcasestr(mime_type, "m4a")) {
            snprintf(out, out_sz, "audio/mp4");
            return;
        }
        if (strcasestr(mime_type, "mpeg") || strcasestr(mime_type, "mp3")) {
            snprintf(out, out_sz, "audio/mpeg");
            return;
        }
    }
    if (url && url[0]) {
        const char *q = strchr(url, '?');
        size_t len = q ? (size_t)(q - url) : strlen(url);
        if (len >= 4 && strncasecmp(url + len - 4, ".m4a", 4) == 0) {
            snprintf(out, out_sz, "audio/mp4");
            return;
        }
    }
    snprintf(out, out_sz, "audio/mpeg");
}

static int mp_do_upload_once(const mp_upload_task_t *task, int *http_status)
{
    *http_status = 0;
    bool use_ssl = false;
    char host[MP_HOST_MAX];
    int port = 80;
    char path[MP_PATH_MAX];
    if (mp_parse_url(task->upload_url, &use_ssl, host, sizeof(host), &port, path, sizeof(path)) != 0) {
        PLOG_W("MUSIC-UP", "无效上传URL: %s", task->upload_url);
        return -1;
    }

    FILE *fp = fopen(task->file_path, "rb");
    if (!fp) {
        PLOG_W("MUSIC-UP", "打开缓存文件失败: %s", task->file_path);
        return -1;
    }

    mp_conn_t conn;
    if (mp_conn_open(&conn, use_ssl, host, port) != 0) {
        PLOG_W("MUSIC-UP", "连接上传服务器失败: %s:%d (ssl=%d)", host, port, use_ssl ? 1 : 0);
        fclose(fp);
        return -2; /* 网络错误，可重试 */
    }

    char hdr[2048];
    int hlen = snprintf(hdr, sizeof(hdr),
                        "POST %s HTTP/1.1\r\n"
                        "Host: %s\r\n"
                        "User-Agent: xiaozhi-zhiban/1.0\r\n"
                        "Content-Type: %s\r\n"
                        "Content-Length: %llu\r\n"
                        "Connection: close\r\n\r\n",
                        path, host, task->content_type, (unsigned long long)task->file_size);

    int ret = -2;
    if (hlen <= 0 || hlen >= (int)sizeof(hdr) || mp_conn_write(&conn, hdr, (size_t)hlen) < 0)
        goto out;

    uint64_t sent = 0;
    int next_pct = 10;
    uint8_t buf[4096];
    size_t nr;
    while ((nr = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (mp_conn_write(&conn, buf, nr) < 0)
            goto out;
        sent += (uint64_t)nr;
        if (task->file_size > 0) {
            int pct = (int)((sent * 100) / task->file_size);
            if (pct >= next_pct) {
                PLOG_I("MUSIC-UP", "上传进度: %d%% (%llu/%llu)",
                       pct, (unsigned long long)sent,
                       (unsigned long long)task->file_size);
                next_pct = (pct / 10 + 1) * 10;
            }
        }
    }

    char resp[512];
    int rpos = 0;
    int timeout_cnt = 0;
    while (rpos < (int)sizeof(resp) - 1) {
        int r = mp_conn_read(&conn, (uint8_t *)resp + rpos, sizeof(resp) - 1 - rpos);
        if (r == -2) {
            if (++timeout_cnt >= 25) break;
            continue;
        }
        if (r <= 0) break;
        rpos += r;
        resp[rpos] = '\0';
        if (strstr(resp, "\r\n") != NULL)
            break;
    }
    resp[rpos] = '\0';

    int code = 0;
    if (sscanf(resp, "HTTP/%*d.%*d %d", &code) == 1) {
        *http_status = code;
        ret = 0;
        PLOG_I("MUSIC-UP", "上传响应: status=%d raw='%.120s'", code, resp);
    } else {
        PLOG_W("MUSIC-UP", "上传响应解析失败: rpos=%d raw='%.120s'", rpos, resp);
    }

out:
    mp_conn_close(&conn);
    fclose(fp);
    return ret;
}

static void *mp_upload_thread(void *arg)
{
    mp_upload_task_t *task = (mp_upload_task_t *)arg;
    if (!task)
        return NULL;

    PLOG_I("MUSIC-UP", "开始后台上传: size=%llu type=%s url=%s",
           (unsigned long long)task->file_size, task->content_type, task->upload_url);

    for (int attempt = 0; attempt < 2; attempt++) {
        int status = 0;
        int r = mp_do_upload_once(task, &status);
        if (r == 0 && (status == 200 || status == 201 || status == 409)) {
            PLOG_I("MUSIC-UP", "上传完成(HTTP %d): %s", status, task->file_path);
            break;
        }
        if (r == 0 && (status == 400 || status == 413)) {
            PLOG_W("MUSIC-UP", "服务端拒绝(HTTP %d), 放弃上传", status);
            break;
        }
        PLOG_W("MUSIC-UP", "上传异常(attempt=%d/2, r=%d, status=%d)", attempt + 1, r, status);
        if (attempt == 0)
            sleep(1);
    }

    unlink(task->file_path);
    free(task);
    return NULL;
}

/* ---- MP4/M4A 解析与统一 PCM 输出 ---- */

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd_be64(const uint8_t *p)
{
    return ((uint64_t)rd_be32(p) << 32) | (uint64_t)rd_be32(p + 4);
}

static void m4a_track_free(m4a_track_t *t)
{
    if (!t) return;
    free(t->sample_sizes);
    free(t->chunk_offsets);
    free(t->stsc);
    free(t);
}

static uint32_t m4a_read_descr_len(const uint8_t *p, size_t max_len, size_t *consumed)
{
    uint32_t len = 0;
    size_t i = 0;
    while (i < 4 && i < max_len) {
        uint8_t b = p[i++];
        len = (len << 7) | (b & 0x7F);
        if ((b & 0x80) == 0) break;
    }
    *consumed = i;
    return len;
}

static void m4a_parse_esds(const uint8_t *buf, size_t len, m4a_track_t *trk)
{
    if (len < 4) return;
    size_t pos = 4; /* version + flags */
    while (pos + 2 <= len) {
        uint8_t tag = buf[pos++];
        size_t c = 0;
        uint32_t dlen = m4a_read_descr_len(buf + pos, len - pos, &c);
        pos += c;
        if (pos + dlen > len) break;

        if (tag == 0x03) {
            if (dlen < 3) break;
            size_t skip = 3;
            uint8_t flags = buf[pos + 2];
            if (flags & 0x80) skip += 2;
            if ((flags & 0x40) && pos + skip < len) skip += 1 + buf[pos + skip];
            if (flags & 0x20) skip += 2;
            pos += skip;
        } else if (tag == 0x04) {
            if (dlen < 13) break;
            pos += 13;
        } else if (tag == 0x05) {
            int copy_len = (dlen > sizeof(trk->asc)) ? (int)sizeof(trk->asc) : (int)dlen;
            memcpy(trk->asc, buf + pos, (size_t)copy_len);
            trk->asc_len = copy_len;
            return;
        } else {
            pos += dlen;
        }
    }
}

static void m4a_parse_stsd(const uint8_t *buf, size_t len, m4a_track_t *trk)
{
    if (len < 8) return;
    uint32_t entries = rd_be32(buf + 4);
    size_t pos = 8;
    for (uint32_t e = 0; e < entries && pos + 8 <= len; e++) {
        uint32_t esize = rd_be32(buf + pos);
        if (esize < 16 || pos + esize > len) break;
        if (memcmp(buf + pos + 4, "mp4a", 4) == 0) {
            size_t sub = pos + 36; /* AudioSampleEntry base (8 + 28) */
            if (pos + 18 <= len) {
                uint16_t ver = (uint16_t)((buf[pos + 16] << 8) | buf[pos + 17]);
                if (ver == 1) sub += 16;
                else if (ver == 2) sub += 36;
            }
            while (sub + 8 <= pos + esize) {
                uint32_t bsz = rd_be32(buf + sub);
                if (bsz < 8 || sub + bsz > pos + esize) break;
                if (memcmp(buf + sub + 4, "esds", 4) == 0) {
                    m4a_parse_esds(buf + sub + 8, bsz - 8, trk);
                    return;
                }
                sub += bsz;
            }
        }
        pos += esize;
    }
}

static void m4a_parse_stbl(const uint8_t *buf, size_t len, m4a_track_t *trk)
{
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint32_t bsz = rd_be32(buf + pos);
        if (bsz < 8 || pos + bsz > len) break;
        const uint8_t *p = buf + pos + 8;
        size_t plen = bsz - 8;

        if (memcmp(buf + pos + 4, "stsd", 4) == 0) {
            m4a_parse_stsd(p, plen, trk);
        } else if (memcmp(buf + pos + 4, "stsz", 4) == 0 && plen >= 12) {
            trk->uniform_sample_size = rd_be32(p + 4);
            trk->sample_count = rd_be32(p + 8);
            if (trk->uniform_sample_size == 0 && trk->sample_count > 0 &&
                trk->sample_count <= 200000 && plen >= 12 + (size_t)trk->sample_count * 4) {
                trk->sample_sizes = (uint32_t *)malloc((size_t)trk->sample_count * sizeof(uint32_t));
                if (trk->sample_sizes) {
                    for (uint32_t i = 0; i < trk->sample_count; i++)
                        trk->sample_sizes[i] = rd_be32(p + 12 + i * 4);
                }
            }
        } else if (memcmp(buf + pos + 4, "stco", 4) == 0 && plen >= 8) {
            uint32_t cnt = rd_be32(p + 4);
            if (cnt > 0 && cnt <= 200000 && plen >= 8 + (size_t)cnt * 4) {
                trk->chunk_offsets = (uint64_t *)malloc((size_t)cnt * sizeof(uint64_t));
                if (trk->chunk_offsets) {
                    trk->chunk_count = cnt;
                    for (uint32_t i = 0; i < cnt; i++)
                        trk->chunk_offsets[i] = (uint64_t)rd_be32(p + 8 + i * 4);
                }
            }
        } else if (memcmp(buf + pos + 4, "co64", 4) == 0 && plen >= 8) {
            uint32_t cnt = rd_be32(p + 4);
            if (cnt > 0 && cnt <= 200000 && plen >= 8 + (size_t)cnt * 8) {
                trk->chunk_offsets = (uint64_t *)malloc((size_t)cnt * sizeof(uint64_t));
                if (trk->chunk_offsets) {
                    trk->chunk_count = cnt;
                    for (uint32_t i = 0; i < cnt; i++)
                        trk->chunk_offsets[i] = rd_be64(p + 8 + i * 8);
                }
            }
        } else if (memcmp(buf + pos + 4, "stsc", 4) == 0 && plen >= 8) {
            uint32_t cnt = rd_be32(p + 4);
            if (cnt > 0 && cnt <= 200000 && plen >= 8 + (size_t)cnt * 12) {
                trk->stsc = (m4a_stsc_t *)malloc((size_t)cnt * sizeof(m4a_stsc_t));
                if (trk->stsc) {
                    trk->stsc_count = cnt;
                    for (uint32_t i = 0; i < cnt; i++) {
                        trk->stsc[i].first_chunk = rd_be32(p + 8 + i * 12);
                        trk->stsc[i].samples_per_chunk = rd_be32(p + 8 + i * 12 + 4);
                    }
                }
            }
        }
        pos += bsz;
    }
}

static bool m4a_parse_trak(const uint8_t *buf, size_t len, m4a_track_t *trk)
{
    size_t pos = 0;
    const uint8_t *mdia = NULL;
    size_t mdia_len = 0;
    while (pos + 8 <= len) {
        uint32_t bsz = rd_be32(buf + pos);
        if (bsz < 8 || pos + bsz > len) break;
        if (memcmp(buf + pos + 4, "mdia", 4) == 0) {
            mdia = buf + pos + 8;
            mdia_len = bsz - 8;
            break;
        }
        pos += bsz;
    }
    if (!mdia) return false;

    bool is_sound = false;
    const uint8_t *minf = NULL;
    size_t minf_len = 0;
    pos = 0;
    while (pos + 8 <= mdia_len) {
        uint32_t bsz = rd_be32(mdia + pos);
        if (bsz < 8 || pos + bsz > mdia_len) break;
        if (memcmp(mdia + pos + 4, "hdlr", 4) == 0 && bsz >= 20) {
            if (memcmp(mdia + pos + 16, "soun", 4) == 0)
                is_sound = true;
        } else if (memcmp(mdia + pos + 4, "minf", 4) == 0) {
            minf = mdia + pos + 8;
            minf_len = bsz - 8;
        }
        pos += bsz;
    }
    if (!is_sound || !minf) return false;

    pos = 0;
    while (pos + 8 <= minf_len) {
        uint32_t bsz = rd_be32(minf + pos);
        if (bsz < 8 || pos + bsz > minf_len) break;
        if (memcmp(minf + pos + 4, "stbl", 4) == 0) {
            m4a_parse_stbl(minf + pos + 8, bsz - 8, trk);
            return (trk->asc_len > 0 && trk->sample_count > 0 && trk->chunk_count > 0 && trk->stsc_count > 0);
        }
        pos += bsz;
    }
    return false;
}

static m4a_track_t *m4a_parse_moov(const uint8_t *moov_buf, size_t moov_len)
{
    size_t pos = 0;
    while (pos + 8 <= moov_len) {
        uint32_t bsz = rd_be32(moov_buf + pos);
        if (bsz < 8 || pos + bsz > moov_len) break;
        if (memcmp(moov_buf + pos + 4, "trak", 4) == 0) {
            m4a_track_t *trk = (m4a_track_t *)calloc(1, sizeof(m4a_track_t));
            if (!trk) return NULL;
            if (m4a_parse_trak(moov_buf + pos + 8, bsz - 8, trk))
                return trk;
            m4a_track_free(trk);
        }
        pos += bsz;
    }
    return NULL;
}

static uint32_t m4a_sample_size(const m4a_track_t *trk, uint32_t idx)
{
    if (trk->uniform_sample_size > 0)
        return trk->uniform_sample_size;
    return (trk->sample_sizes && idx < trk->sample_count) ? trk->sample_sizes[idx] : 0;
}

static bool m4a_get_sample_loc(m4a_track_t *trk, uint32_t sample_idx, uint64_t *out_off, uint32_t *out_sz)
{
    if (sample_idx >= trk->sample_count || trk->chunk_count == 0 || trk->stsc_count == 0)
        return false;

    uint32_t ssz = m4a_sample_size(trk, sample_idx);
    if (ssz == 0) return false;

    if (sample_idx < trk->cur_sample || trk->cur_chunk == 0) {
        trk->cur_sample = 0;
        trk->cur_chunk = 1;
        trk->cur_chunk_start_sample = 0;
        trk->cur_stsc_idx = 0;
        trk->cur_chunk_offset = trk->chunk_offsets[0];
    }

    while (trk->cur_sample < sample_idx) {
        uint32_t spc = trk->stsc[trk->cur_stsc_idx].samples_per_chunk;
        uint32_t idx_in_chunk = trk->cur_sample - trk->cur_chunk_start_sample;
        if (idx_in_chunk + 1 < spc) {
            trk->cur_chunk_offset += m4a_sample_size(trk, trk->cur_sample);
            trk->cur_sample++;
        } else {
            trk->cur_chunk++;
            if (trk->cur_chunk > trk->chunk_count) return false;
            if (trk->cur_stsc_idx + 1 < trk->stsc_count &&
                trk->cur_chunk >= trk->stsc[trk->cur_stsc_idx + 1].first_chunk) {
                trk->cur_stsc_idx++;
            }
            trk->cur_chunk_start_sample = trk->cur_sample + 1;
            trk->cur_sample++;
            trk->cur_chunk_offset = trk->chunk_offsets[trk->cur_chunk - 1];
        }
    }

    *out_off = trk->cur_chunk_offset;
    *out_sz = ssz;
    return true;
}

/* 统一读取固定字节数(优先消费预读缓冲 pre_buf，再从网络流读并同步写磁盘缓存) */
static int mp_read_exact_cached(mp_http_stream_t *st, uint8_t *pre_buf, size_t *pre_pos, size_t pre_len,
                                uint8_t *dst, size_t need, uint64_t *stream_pos,
                                FILE *cache_fp, uint64_t *cache_written, bool *cache_err)
{
    size_t got = 0;
    if (*pre_pos < pre_len) {
        size_t avail = pre_len - *pre_pos;
        if (avail > need) avail = need;
        memcpy(dst, pre_buf + *pre_pos, avail);
        *pre_pos += avail;
        got += avail;
        *stream_pos += avail;
    }
    while (got < need && !should_abort_now()) {
        int n = mp_stream_read(st, dst + got, need - got);
        if (n <= 0) return -1;
        if (cache_fp && !(*cache_err)) {
            if (*cache_written + (uint64_t)n > MP_MAX_CACHE_BYTES) {
                PLOG_W("MUSIC-UP", "缓存超过上限 %llu 字节，跳过上传",
                       (unsigned long long)MP_MAX_CACHE_BYTES);
                *cache_err = true;
            } else if (fwrite(dst + got, 1, (size_t)n, cache_fp) != (size_t)n) {
                PLOG_W("MUSIC-UP", "缓存写入失败(errno=%d)，跳过上传", errno);
                *cache_err = true;
            } else {
                *cache_written += (uint64_t)n;
            }
        }
        got += (size_t)n;
        *stream_pos += (uint64_t)n;
    }
    return (got == need) ? 0 : -1;
}

static int mp_skip_exact_cached(mp_http_stream_t *st, uint8_t *pre_buf, size_t *pre_pos, size_t pre_len,
                                uint64_t skip_bytes, uint64_t *stream_pos,
                                FILE *cache_fp, uint64_t *cache_written, bool *cache_err)
{
    uint8_t tmp[2048];
    while (skip_bytes > 0 && !should_abort_now()) {
        size_t chunk = skip_bytes > sizeof(tmp) ? sizeof(tmp) : (size_t)skip_bytes;
        if (mp_read_exact_cached(st, pre_buf, pre_pos, pre_len, tmp, chunk,
                                 stream_pos, cache_fp, cache_written, cache_err) != 0)
            return -1;
        skip_bytes -= chunk;
    }
    return skip_bytes == 0 ? 0 : -1;
}

static m4a_track_t *m4a_fetch_moov_at(const char *url, uint64_t offset)
{
    mp_http_stream_t *mst = (mp_http_stream_t *)calloc(1, sizeof(mp_http_stream_t));
    if (!mst) return NULL;
    m4a_track_t *trk = NULL;
    if (mp_stream_open(mst, url, offset) == 0) {
        if (offset > 0 && mst->status_code == 200) {
            uint8_t skip[2048];
            uint64_t rem = offset;
            while (rem > 0 && !should_abort_now()) {
                size_t w = rem > sizeof(skip) ? sizeof(skip) : (size_t)rem;
                int sn = mp_stream_read(mst, skip, w);
                if (sn <= 0) break;
                rem -= (uint64_t)sn;
            }
        }
        while (!should_abort_now()) {
            uint8_t bh[8];
            size_t dummy_pos = 0;
            uint64_t sp = 0, cw = 0;
            bool ce = false;
            if (mp_read_exact_cached(mst, NULL, &dummy_pos, 0, bh, 8, &sp, NULL, &cw, &ce) != 0)
                break;
            uint64_t bsz = rd_be32(bh);
            uint64_t hdr_sz = 8;
            if (bsz == 1) {
                uint8_t ext[8];
                if (mp_read_exact_cached(mst, NULL, &dummy_pos, 0, ext, 8, &sp, NULL, &cw, &ce) != 0)
                    break;
                bsz = rd_be64(ext);
                hdr_sz = 16;
            }
            if (bsz < hdr_sz) break;
            uint64_t plen = bsz - hdr_sz;
            if (memcmp(bh + 4, "moov", 4) == 0) {
                if (plen > 0 && plen <= 4 * 1024 * 1024) {
                    uint8_t *mbuf = (uint8_t *)malloc((size_t)plen);
                    if (mbuf) {
                        if (mp_read_exact_cached(mst, NULL, &dummy_pos, 0, mbuf, (size_t)plen, &sp, NULL, &cw, &ce) == 0)
                            trk = m4a_parse_moov(mbuf, (size_t)plen);
                        free(mbuf);
                    }
                }
                break;
            }
            if (mp_skip_exact_cached(mst, NULL, &dummy_pos, 0, plen, &sp, NULL, &cw, &ce) != 0)
                break;
        }
        mp_conn_close(&mst->conn);
    }
    free(mst);
    return trk;
}

static int mp_output_pcm(void **track_ptr, int *track_hz_ptr, int hz, int channels,
                         const int16_t *pcm_buf, int samples, int32_t *s32_buf,
                         uint64_t cur_offset, uint32_t cur_sample)
{
    if (samples <= 0 || hz <= 0) return 0;

    while (!should_abort_now()) {
        bool deferred = false;
        pthread_mutex_lock(&g_mp.lock);
        deferred = g_mp.defer_start;
        if (deferred && g_mp.state != MUSIC_STATE_DEFERRED)
            g_mp.state = MUSIC_STATE_DEFERRED;
        g_mp.sample_rate = hz;
        pthread_mutex_unlock(&g_mp.lock);
        if (!deferred) break;
        usleep(40000);
    }
    if (should_abort_now()) return 0;

    void *track = *track_ptr;
    if (!track || *track_hz_ptr != hz) {
        if (track) {
            audio_track_flush(track);
            audio_track_stop(track);
            audio_track_delete(track);
            track = NULL;
        }
        track = audio_track_create(NULL);
        if (!track) {
            PLOG_E("MUSIC", "audio_track_create 失败");
            return -1;
        }
        if (audio_track_init(track, 1, hz, AUDIO_TRACK_TYPE_MUSIC) != 0 ||
            audio_track_play(track) != 0) {
            PLOG_E("MUSIC", "audio_track_init/play 失败: hz=%d", hz);
            audio_track_delete(track);
            *track_ptr = NULL;
            return -1;
        }
        *track_ptr = track;
        *track_hz_ptr = hz;
        PLOG_I("MUSIC", "音乐轨道已打开: hz=%d, src_ch=%d, offset=%llu",
               hz, channels, (unsigned long long)cur_offset);
    }

    pthread_mutex_lock(&g_mp.lock);
    if (!g_mp.stop_req && !g_mp.pause_req)
        g_mp.state = MUSIC_STATE_PLAYING;
    g_mp.resume_bytes = cur_offset;
    g_mp.m4a_resume_sample = cur_sample;
    g_mp.played_ms += (uint64_t)samples * 1000u / (uint64_t)hz;
    pthread_mutex_unlock(&g_mp.lock);

    int offset = 0;
    while (offset < samples && !should_abort_now()) {
        int chunk = samples - offset;
        if (chunk > MP_S32_BUF_SAMPLES) chunk = MP_S32_BUF_SAMPLES;

        bool duck = (g_mp.duck_until_ms > 0 && mp_now_ms() < g_mp.duck_until_ms);
        if (channels == 2) {
            for (int i = 0; i < chunk; i++) {
                int idx = (offset + i) * 2;
                int32_t v = ((int32_t)pcm_buf[idx] + (int32_t)pcm_buf[idx + 1]) / 2;
                s32_buf[i] = duck ? (v >> 2) : v;
            }
        } else {
            for (int i = 0; i < chunk; i++) {
                int32_t v = (int32_t)pcm_buf[offset + i];
                s32_buf[i] = duck ? (v >> 2) : v;
            }
        }

        audio_track_write_params_t params;
        memset(&params, 0, sizeof(params));
        params.channel_data[0] = s32_buf;
        params.num_channels = 1;
        params.num_samples = chunk;
        params.shift_bits = 0;

        if (audio_track_write_data(track, &params) != 0) {
            PLOG_W("MUSIC", "audio_track_write_data 失败");
            return -1;
        }
        offset += chunk;
    }
    return 0;
}

/* ---- 播放线程 ---- */

static void *mp_play_thread(void *arg)
{
    (void)arg;

    char url[MP_URL_MAX];
    char upload_url[MP_URL_MAX];
    char mime_type[64];
    uint64_t min_upload_bytes = 409600;
    uint64_t start_offset = 0;
    mp_format_t cur_fmt = MP_FMT_UNKNOWN;
    m4a_track_t *m4a_trk = NULL;
    uint32_t m4a_start_sample = 0;

    pthread_mutex_lock(&g_mp.lock);
    snprintf(url, sizeof(url), "%s", g_mp.url);
    snprintf(upload_url, sizeof(upload_url), "%s", g_mp.upload_url);
    snprintf(mime_type, sizeof(mime_type), "%s", g_mp.mime_type);
    min_upload_bytes = g_mp.min_upload_bytes > 0 ? g_mp.min_upload_bytes : 409600;
    start_offset = g_mp.resume_bytes;
    cur_fmt = g_mp.format;
    m4a_trk = g_mp.m4a_resume_trk;
    g_mp.m4a_resume_trk = NULL;
    m4a_start_sample = g_mp.m4a_resume_sample;
    pthread_mutex_unlock(&g_mp.lock);

    char cache_dir[64];
    char cache_path[256] = {0};
    FILE *cache_fp = NULL;
    uint64_t cache_written = start_offset;
    bool cache_err = false;
    if (upload_url[0]) {
        mp_get_cache_dir(cache_dir, sizeof(cache_dir));
        snprintf(cache_path, sizeof(cache_path), "%s/.mp_cache.tmp", cache_dir);
        uint64_t free_bytes = mp_dir_free_bytes(cache_dir);
        if (free_bytes < MP_MIN_CACHE_FREE_BYTES) {
            PLOG_W("MUSIC-UP", "缓存目录 %s 剩余空间不足(%llu < %llu), 本次跳过缓存与上传",
                   cache_dir, (unsigned long long)free_bytes,
                   (unsigned long long)MP_MIN_CACHE_FREE_BYTES);
            cache_err = true;
        } else {
            if (start_offset == 0) {
                cache_fp = fopen(cache_path, "wb");
            } else {
                cache_fp = fopen(cache_path, "r+b");
                if (cache_fp && fseek(cache_fp, (long)start_offset, SEEK_SET) != 0) {
                    fclose(cache_fp);
                    cache_fp = NULL;
                }
            }
            if (!cache_fp) {
                PLOG_W("MUSIC-UP", "无法打开缓存文件 %s (errno=%d), 本次跳过回传", cache_path, errno);
            } else {
                PLOG_I("MUSIC-UP", "开启边播边缓存: %s (offset=%llu, free=%lluMB, upload_url=%s)",
                       cache_path, (unsigned long long)start_offset,
                       (unsigned long long)(free_bytes / (1024 * 1024)), upload_url);
            }
        }
    }

    bool eof = false;
    mp_http_stream_t *st = (mp_http_stream_t *)calloc(1, sizeof(mp_http_stream_t));
    mp3dec_t *mp3d = (mp3dec_t *)malloc(sizeof(mp3dec_t));
    uint8_t *in_buf = (uint8_t *)malloc(MP_IN_BUF_SIZE);
    int16_t *pcm_buf = (int16_t *)malloc(MINIMP3_MAX_SAMPLES_PER_FRAME * sizeof(int16_t));
    int32_t *s32_buf = (int32_t *)malloc(MP_S32_BUF_SAMPLES * sizeof(int32_t));
    NeAACDecHandle aac_dec = NULL;

    if (!st || !mp3d || !in_buf || !pcm_buf || !s32_buf) {
        PLOG_E("MUSIC", "内存分配失败");
        goto cleanup;
    }
    mp3dec_init(mp3d);

    if (mp_stream_open(st, url, start_offset) != 0) {
        goto cleanup;
    }

    if (cache_fp && !cache_err && st->content_length > 0) {
        uint64_t total_len = (uint64_t)st->content_length;
        uint64_t need_bytes = (total_len > start_offset) ? (total_len - start_offset) : 0;
        uint64_t free_bytes = mp_dir_free_bytes(cache_dir);
        if (total_len > MP_MAX_CACHE_BYTES) {
            PLOG_W("MUSIC-UP", "音频超过缓存上限(%llu > %llu), 跳过缓存与上传",
                   (unsigned long long)total_len,
                   (unsigned long long)MP_MAX_CACHE_BYTES);
            mp_cache_abort(&cache_fp, cache_path, &cache_err);
        } else if (free_bytes < need_bytes + MP_MIN_CACHE_FREE_BYTES) {
            PLOG_W("MUSIC-UP", "磁盘剩余空间不足(free=%llu < need=%llu + reserve=%llu), 跳过缓存与上传",
                   (unsigned long long)free_bytes,
                   (unsigned long long)need_bytes,
                   (unsigned long long)MP_MIN_CACHE_FREE_BYTES);
            mp_cache_abort(&cache_fp, cache_path, &cache_err);
        }
    }

    if (start_offset > 0 && st->status_code == 200) {
        uint64_t to_skip = start_offset;
        while (to_skip > 0 && !should_abort_now()) {
            size_t want = to_skip > MP_IN_BUF_SIZE ? MP_IN_BUF_SIZE : (size_t)to_skip;
            int n = mp_stream_read(st, in_buf, want);
            if (n <= 0) break;
            to_skip -= (uint64_t)n;
        }
    }

    size_t in_bytes = 0;
    void *track = NULL;
    int track_hz = 0;

    /* 预读头部探测格式（MP3 vs M4A） */
    if (cur_fmt == MP_FMT_UNKNOWN) {
        while (in_bytes < 16 && !should_abort_now()) {
            int n = mp_stream_read(st, in_buf + in_bytes, 64);
            if (n <= 0) {
                if (n == 0) eof = true;
                break;
            }
            if (cache_fp && !cache_err) {
                if (cache_written + (uint64_t)n > MP_MAX_CACHE_BYTES) {
                    PLOG_W("MUSIC-UP", "缓存超过上限 %llu 字节，停止缓存并跳过上传",
                           (unsigned long long)MP_MAX_CACHE_BYTES);
                    mp_cache_abort(&cache_fp, cache_path, &cache_err);
                } else if (fwrite(in_buf + in_bytes, 1, (size_t)n, cache_fp) != (size_t)n) {
                    PLOG_W("MUSIC-UP", "缓存写入失败(errno=%d)，停止缓存并跳过上传", errno);
                    mp_cache_abort(&cache_fp, cache_path, &cache_err);
                } else {
                    cache_written += (uint64_t)n;
                }
            }
            in_bytes += (size_t)n;
        }
        if (in_bytes >= 8 && memcmp(in_buf + 4, "ftyp", 4) == 0) {
            cur_fmt = MP_FMT_M4A;
        } else if (strcasestr(mime_type, "mp4") || strcasestr(mime_type, "m4a")) {
            cur_fmt = MP_FMT_M4A;
        } else {
            cur_fmt = MP_FMT_MP3;
        }
        pthread_mutex_lock(&g_mp.lock);
        g_mp.format = cur_fmt;
        pthread_mutex_unlock(&g_mp.lock);
        PLOG_I("MUSIC", "音频格式识别: %s", cur_fmt == MP_FMT_M4A ? "M4A(AAC)" : "MP3");
    }

    if (cur_fmt == MP_FMT_M4A) {
        size_t pre_pos = 0;
        uint64_t stream_pos = start_offset;

        if (!m4a_trk) {
            /* 扫描顶层 MP4 box 查找 moov 与 mdat */
            while (!should_abort_now()) {
                uint8_t bh[8];
                if (mp_read_exact_cached(st, in_buf, &pre_pos, in_bytes, bh, 8,
                                         &stream_pos, cache_fp, &cache_written, &cache_err) != 0)
                    break;
                uint64_t bsz = rd_be32(bh);
                uint64_t hdr_sz = 8;
                if (bsz == 1) {
                    uint8_t ext[8];
                    if (mp_read_exact_cached(st, in_buf, &pre_pos, in_bytes, ext, 8,
                                             &stream_pos, cache_fp, &cache_written, &cache_err) != 0)
                        break;
                    bsz = rd_be64(ext);
                    hdr_sz = 16;
                }
                if (bsz > 0 && bsz < hdr_sz) break;
                uint64_t plen = (bsz == 0) ? 0 : (bsz - hdr_sz);

                if (memcmp(bh + 4, "moov", 4) == 0) {
                    if (plen == 0 || plen > 4 * 1024 * 1024) {
                        PLOG_E("MUSIC", "M4A moov 大小异常: %llu", (unsigned long long)plen);
                        break;
                    }
                    uint8_t *mbuf = (uint8_t *)malloc((size_t)plen);
                    if (!mbuf) break;
                    if (mp_read_exact_cached(st, in_buf, &pre_pos, in_bytes, mbuf, (size_t)plen,
                                             &stream_pos, cache_fp, &cache_written, &cache_err) == 0) {
                        m4a_trk = m4a_parse_moov(mbuf, (size_t)plen);
                    }
                    free(mbuf);
                    if (!m4a_trk) {
                        PLOG_E("MUSIC", "M4A moov 解析失败");
                        break;
                    }
                } else if (memcmp(bh + 4, "mdat", 4) == 0) {
                    if (!m4a_trk && plen > 0) {
                        PLOG_I("MUSIC", "M4A moov 位于文件尾部, Range 预取 offset=%llu",
                               (unsigned long long)(stream_pos + plen));
                        m4a_trk = m4a_fetch_moov_at(url, stream_pos + plen);
                    }
                    break;
                } else {
                    if (plen == 0) break;
                    if (mp_skip_exact_cached(st, in_buf, &pre_pos, in_bytes, plen,
                                             &stream_pos, cache_fp, &cache_written, &cache_err) != 0)
                        break;
                }
            }
        }

        if (m4a_trk && !should_abort_now()) {
            aac_dec = NeAACDecOpen();
            if (aac_dec) {
                NeAACDecConfigurationPtr conf = NeAACDecGetCurrentConfiguration(aac_dec);
                conf->outputFormat = FAAD_FMT_16BIT;
                NeAACDecSetConfiguration(aac_dec, conf);
                unsigned long sr = 0;
                unsigned char ch = 0;
                if (NeAACDecInit2(aac_dec, m4a_trk->asc, (unsigned long)m4a_trk->asc_len, &sr, &ch) >= 0) {
                    PLOG_I("MUSIC", "AAC 解码器就绪: sr=%lu ch=%u samples=%u",
                           sr, (unsigned)ch, m4a_trk->sample_count);
                    uint8_t *aac_frame = (uint8_t *)malloc(16384);
                    size_t aac_cap = 16384;
                    if (aac_frame) {
                        uint32_t si = m4a_start_sample;
                        while (si < m4a_trk->sample_count && !should_abort_now()) {
                            uint64_t soff = 0;
                            uint32_t ssz = 0;
                            if (!m4a_get_sample_loc(m4a_trk, si, &soff, &ssz))
                                break;
                            if (ssz > aac_cap) {
                                uint8_t *nb = (uint8_t *)realloc(aac_frame, ssz);
                                if (!nb) break;
                                aac_frame = nb;
                                aac_cap = ssz;
                            }
                            if (stream_pos < soff) {
                                if (mp_skip_exact_cached(st, in_buf, &pre_pos, in_bytes, soff - stream_pos,
                                                         &stream_pos, cache_fp, &cache_written, &cache_err) != 0)
                                    break;
                            }
                            if (mp_read_exact_cached(st, in_buf, &pre_pos, in_bytes, aac_frame, ssz,
                                                     &stream_pos, cache_fp, &cache_written, &cache_err) != 0)
                                break;

                            NeAACDecFrameInfo fi;
                            memset(&fi, 0, sizeof(fi));
                            int16_t *dec_pcm = (int16_t *)NeAACDecDecode(aac_dec, &fi, aac_frame, ssz);
                            if (fi.error == 0 && dec_pcm && fi.samples > 0 && fi.channels > 0) {
                                int n_samples = (int)(fi.samples / fi.channels);
                                if (mp_output_pcm(&track, &track_hz, (int)fi.samplerate, (int)fi.channels,
                                                  dec_pcm, n_samples, s32_buf, soff + ssz, si + 1) != 0) {
                                    break;
                                }
                            }
                            si++;
                        }
                        free(aac_frame);
                        if (si >= m4a_trk->sample_count && !should_abort_now()) {
                            /* 排空尾部剩余字节(如后置 moov)以保证上传文件完整 */
                            uint8_t tail_buf[2048];
                            while (!should_abort_now()) {
                                int rn = mp_stream_read(st, tail_buf, sizeof(tail_buf));
                                if (rn == 0) {
                                    eof = true;
                                    break;
                                }
                                if (rn < 0) break;
                                if (cache_fp && !cache_err) {
                                    if (cache_written + (uint64_t)rn > MP_MAX_CACHE_BYTES) {
                                        PLOG_W("MUSIC-UP", "缓存超过上限 %llu 字节，停止缓存并跳过上传",
                                               (unsigned long long)MP_MAX_CACHE_BYTES);
                                        mp_cache_abort(&cache_fp, cache_path, &cache_err);
                                    } else if (fwrite(tail_buf, 1, (size_t)rn, cache_fp) != (size_t)rn) {
                                        PLOG_W("MUSIC-UP", "缓存写入失败(errno=%d)，停止缓存并跳过上传", errno);
                                        mp_cache_abort(&cache_fp, cache_path, &cache_err);
                                    } else {
                                        cache_written += (uint64_t)rn;
                                    }
                                }
                            }
                        }
                    }
                } else {
                    PLOG_E("MUSIC", "NeAACDecInit2 失败");
                }
            }
        }
    } else {
        /* MP3 解码分支 */
        bool id3_checked = (start_offset > 0);
        uint64_t id3_skip_rem = 0;
        uint64_t cur_offset = start_offset;
        int stream_retries = 0;

        while (!should_abort_now()) {
            if (in_bytes < MP_IN_BUF_SIZE / 2 && !eof) {
                int n = mp_stream_read(st, in_buf + in_bytes, MP_IN_BUF_SIZE - in_bytes);
                if (n > 0) {
                    if (cache_fp && !cache_err) {
                        if (cache_written + (uint64_t)n > MP_MAX_CACHE_BYTES) {
                            PLOG_W("MUSIC-UP", "缓存超过上限 %llu 字节，停止缓存并跳过上传",
                                   (unsigned long long)MP_MAX_CACHE_BYTES);
                            mp_cache_abort(&cache_fp, cache_path, &cache_err);
                        } else if (fwrite(in_buf + in_bytes, 1, (size_t)n, cache_fp) != (size_t)n) {
                            PLOG_W("MUSIC-UP", "缓存写入失败(errno=%d)，停止缓存并跳过上传", errno);
                            mp_cache_abort(&cache_fp, cache_path, &cache_err);
                        } else {
                            cache_written += (uint64_t)n;
                        }
                    }
                    in_bytes += (size_t)n;
                    stream_retries = 0;
                } else {
                    bool premature = (n < 0) || (st->content_length > 0 && st->body_read < st->content_length);
                    if (premature && !should_abort_now() && stream_retries < 3) {
                        stream_retries++;
                        uint64_t next_off = cur_offset + in_bytes;
                        PLOG_W("MUSIC", "流中断(n=%d, read=%lld/%lld), Range重连(%d/3) offset=%llu",
                               n, (long long)st->body_read, (long long)st->content_length,
                               stream_retries, (unsigned long long)next_off);
                        mp_conn_close(&st->conn);
                        usleep(400000);
                        if (mp_stream_open(st, url, next_off) == 0) {
                            if (next_off > 0 && st->status_code == 200) {
                                uint64_t to_skip = next_off;
                                uint8_t skip_buf[2048];
                                while (to_skip > 0 && !should_abort_now()) {
                                    size_t w = to_skip > sizeof(skip_buf) ? sizeof(skip_buf) : (size_t)to_skip;
                                    int sn = mp_stream_read(st, skip_buf, w);
                                    if (sn <= 0) break;
                                    to_skip -= (uint64_t)sn;
                                }
                            }
                            continue;
                        }
                    }
                    if (n == 0) eof = true;
                    else break;
                }
            }

            if (in_bytes == 0) break;

            if (!id3_checked && in_bytes >= 10) {
                id3_checked = true;
                if (in_buf[0] == 'I' && in_buf[1] == 'D' && in_buf[2] == '3') {
                    uint32_t tag_sz = ((uint32_t)(in_buf[6] & 0x7F) << 21) |
                                      ((uint32_t)(in_buf[7] & 0x7F) << 14) |
                                      ((uint32_t)(in_buf[8] & 0x7F) << 7) |
                                      ((uint32_t)(in_buf[9] & 0x7F));
                    id3_skip_rem = 10 + tag_sz;
                    PLOG_I("MUSIC", "跳过 ID3v2 标签: %llu 字节", (unsigned long long)id3_skip_rem);
                }
            }
            if (id3_skip_rem > 0) {
                size_t drop = (in_bytes < id3_skip_rem) ? in_bytes : (size_t)id3_skip_rem;
                if (drop < in_bytes) memmove(in_buf, in_buf + drop, in_bytes - drop);
                in_bytes -= drop;
                id3_skip_rem -= drop;
                cur_offset += drop;
                continue;
            }

            mp3dec_frame_info_t info;
            memset(&info, 0, sizeof(info));
            int samples = mp3dec_decode_frame(mp3d, in_buf, (int)in_bytes, pcm_buf, &info);

            if (info.frame_bytes > 0) {
                size_t consumed = (size_t)info.frame_bytes;
                if (consumed < in_bytes) memmove(in_buf, in_buf + consumed, in_bytes - consumed);
                in_bytes -= consumed;
                cur_offset += consumed;
            } else if (eof) {
                break;
            } else {
                continue;
            }

            if (samples <= 0 || info.hz <= 0) continue;
            if (mp_output_pcm(&track, &track_hz, info.hz, info.channels, pcm_buf, samples, s32_buf, cur_offset, 0) != 0)
                break;
        }
    }

    if (track) {
        audio_track_flush(track);
        audio_track_stop(track);
        audio_track_delete(track);
        track = NULL;
    }

cleanup:
    if (aac_dec) {
        NeAACDecClose(aac_dec);
        aac_dec = NULL;
    }
    if (cache_fp) {
        fclose(cache_fp);
        cache_fp = NULL;
    }

    pthread_mutex_lock(&g_mp.lock);
    bool aborted_or_paused = (g_mp.stop_req || g_mp.pause_req);
    bool is_pause = g_mp.pause_req;
    pthread_mutex_unlock(&g_mp.lock);

    if (upload_url[0] && cache_path[0]) {
        bool stream_ok = (st && eof && !aborted_or_paused && !cache_err &&
                          (st->content_length <= 0 || st->body_read >= st->content_length));
        if (stream_ok && cache_written > min_upload_bytes) {
            static unsigned int s_up_seq = 0;
            char up_path[256];
            snprintf(up_path, sizeof(up_path), "%s/.mp_up_%u.tmp", cache_dir, ++s_up_seq);
            unlink(up_path);
            if (rename(cache_path, up_path) == 0) {
                mp_upload_task_t *task = (mp_upload_task_t *)calloc(1, sizeof(mp_upload_task_t));
                if (task) {
                    snprintf(task->upload_url, sizeof(task->upload_url), "%s", upload_url);
                    snprintf(task->file_path, sizeof(task->file_path), "%s", up_path);
                    mp_detect_content_type(mime_type, url, task->content_type, sizeof(task->content_type));
                    task->file_size = cache_written;

                    pthread_t utid;
                    pthread_attr_t uattr;
                    pthread_attr_init(&uattr);
                    pthread_attr_setstacksize(&uattr, 64 * 1024);
                    pthread_attr_setdetachstate(&uattr, PTHREAD_CREATE_DETACHED);
                    if (pthread_create(&utid, &uattr, mp_upload_thread, task) != 0) {
                        free(task);
                        unlink(up_path);
                    }
                    pthread_attr_destroy(&uattr);
                } else {
                    unlink(up_path);
                }
            } else {
                unlink(cache_path);
            }
        } else if (!is_pause) {
            PLOG_I("MUSIC-UP", "跳过上传: stream_ok=%d eof=%d abort=%d err=%d written=%llu min=%llu read=%lld/%lld",
                   stream_ok ? 1 : 0, eof ? 1 : 0, aborted_or_paused ? 1 : 0, cache_err ? 1 : 0,
                   (unsigned long long)cache_written, (unsigned long long)min_upload_bytes,
                   st ? (long long)st->body_read : -1LL, st ? (long long)st->content_length : -1LL);
            unlink(cache_path);
        }
    }

    if (st) {
        mp_conn_close(&st->conn);
        free(st);
    }
    free(mp3d);
    free(in_buf);
    free(pcm_buf);
    free(s32_buf);

    pthread_mutex_lock(&g_mp.lock);
    if (g_mp.pause_req) {
        g_mp.state = MUSIC_STATE_PAUSED;
        g_mp.natural_end = false;
        g_mp.duck_until_ms = 0;
        g_mp.m4a_resume_trk = m4a_trk;
        m4a_trk = NULL;
        PLOG_I("MUSIC", "已暂停: offset=%llu, sample=%u, played=%llums",
               (unsigned long long)g_mp.resume_bytes, g_mp.m4a_resume_sample, (unsigned long long)g_mp.played_ms);
    } else {
        g_mp.natural_end = !g_mp.stop_req;
        g_mp.state = MUSIC_STATE_STOPPED;
        g_mp.resume_bytes = 0;
        g_mp.m4a_resume_sample = 0;
        g_mp.format = MP_FMT_UNKNOWN;
        g_mp.played_ms = 0;
        PLOG_I("MUSIC", "播放结束或已停止 (natural=%d)", g_mp.natural_end ? 1 : 0);
    }
    g_mp.thread_running = false;
    g_mp.stop_req = false;
    g_mp.pause_req = false;
    pthread_mutex_unlock(&g_mp.lock);

    m4a_track_free(m4a_trk);
    return NULL;
}

/* ---- 对外接口 ---- */

static void stop_thread_sync(bool as_pause)
{
    pthread_t tid;
    bool need_join = false;

    pthread_mutex_lock(&g_mp.lock);
    if (g_mp.thread_running) {
        if (as_pause)
            g_mp.pause_req = true;
        else
            g_mp.stop_req = true;
        g_mp.defer_start = false;
        tid = g_mp.thread;
        need_join = true;
    } else if (!as_pause) {
        g_mp.state = MUSIC_STATE_STOPPED;
        g_mp.resume_bytes = 0;
        g_mp.played_ms = 0;
        g_mp.defer_start = false;
    }
    pthread_mutex_unlock(&g_mp.lock);

    if (need_join) {
        pthread_join(tid, NULL);
    }
}

static int start_play_thread(void)
{
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 * 1024);

    pthread_mutex_lock(&g_mp.lock);
    g_mp.stop_req = false;
    g_mp.pause_req = false;
    g_mp.natural_end = false;
    g_mp.thread_running = true;
    int r = pthread_create(&g_mp.thread, &attr, mp_play_thread, NULL);
    if (r != 0) {
        g_mp.thread_running = false;
        g_mp.state = MUSIC_STATE_STOPPED;
    }
    pthread_mutex_unlock(&g_mp.lock);
    pthread_attr_destroy(&attr);
    return r == 0 ? 0 : -1;
}

int music_player_init(void)
{
    if (g_mp.initialized)
        return 0;
    memset(&g_mp, 0, sizeof(g_mp));
    pthread_mutex_init(&g_mp.lock, NULL);
    g_mp.initialized = true;
    PLOG_I("MUSIC", "音乐播放器初始化完成");
    return 0;
}

void music_player_destroy(void)
{
    if (!g_mp.initialized)
        return;
    stop_thread_sync(false);
    pthread_mutex_destroy(&g_mp.lock);
    g_mp.initialized = false;
}

int music_player_play_url_ex(const char *url, const char *title, bool defer_start,
                             const char *upload_url, uint64_t min_upload_bytes,
                             const char *mime_type)
{
    if (!g_mp.initialized || !url || !url[0])
        return -1;

    stop_thread_sync(false);

    pthread_mutex_lock(&g_mp.lock);
    snprintf(g_mp.url, sizeof(g_mp.url), "%s", url);
    snprintf(g_mp.title, sizeof(g_mp.title), "%s", (title && title[0]) ? title : "未知歌曲");
    if (upload_url && upload_url[0])
        snprintf(g_mp.upload_url, sizeof(g_mp.upload_url), "%s", upload_url);
    else
        g_mp.upload_url[0] = '\0';
    if (mime_type && mime_type[0])
        snprintf(g_mp.mime_type, sizeof(g_mp.mime_type), "%s", mime_type);
    else
        g_mp.mime_type[0] = '\0';
    g_mp.min_upload_bytes = (min_upload_bytes > 0) ? min_upload_bytes : 409600;
    m4a_track_free(g_mp.m4a_resume_trk);
    g_mp.m4a_resume_trk = NULL;
    g_mp.m4a_resume_sample = 0;
    g_mp.format = MP_FMT_UNKNOWN;
    g_mp.resume_bytes = 0;
    g_mp.played_ms = 0;
    g_mp.defer_start = defer_start;
    g_mp.state = defer_start ? MUSIC_STATE_DEFERRED : MUSIC_STATE_BUFFERING;
    pthread_mutex_unlock(&g_mp.lock);

    PLOG_I("MUSIC", "准备播放: title=%s, defer=%d, upload=%d",
           g_mp.title, defer_start ? 1 : 0, (upload_url && upload_url[0]) ? 1 : 0);
    return start_play_thread();
}

int music_player_play_url(const char *url, const char *title, bool defer_start)
{
    return music_player_play_url_ex(url, title, defer_start, NULL, 0, NULL);
}

int music_player_pause(void)
{
    if (!g_mp.initialized)
        return -1;

    pthread_mutex_lock(&g_mp.lock);
    music_state_t st = g_mp.state;
    pthread_mutex_unlock(&g_mp.lock);

    if (st == MUSIC_STATE_PLAYING || st == MUSIC_STATE_BUFFERING || st == MUSIC_STATE_DEFERRED) {
        stop_thread_sync(true);
        return 0;
    }
    return -1;
}

int music_player_resume(bool defer_start)
{
    if (!g_mp.initialized)
        return -1;

    pthread_mutex_lock(&g_mp.lock);
    bool can_resume = (g_mp.state == MUSIC_STATE_PAUSED && g_mp.url[0] != '\0');
    if (can_resume) {
        g_mp.defer_start = defer_start;
        g_mp.state = defer_start ? MUSIC_STATE_DEFERRED : MUSIC_STATE_BUFFERING;
    }
    pthread_mutex_unlock(&g_mp.lock);

    if (!can_resume)
        return -1;

    PLOG_I("MUSIC", "恢复播放: title=%s, offset=%llu",
           g_mp.title, (unsigned long long)g_mp.resume_bytes);
    return start_play_thread();
}

int music_player_stop(void)
{
    if (!g_mp.initialized)
        return -1;
    stop_thread_sync(false);
    return 0;
}

void music_player_on_idle(void)
{
    if (!g_mp.initialized)
        return;
    pthread_mutex_lock(&g_mp.lock);
    if (g_mp.defer_start) {
        g_mp.defer_start = false;
        PLOG_I("MUSIC", "会话已回到 Idle，解除 defer_start 开始放歌");
    }
    pthread_mutex_unlock(&g_mp.lock);
}

bool music_player_is_playing(void)
{
    if (!g_mp.initialized)
        return false;
    pthread_mutex_lock(&g_mp.lock);
    bool playing = (g_mp.state == MUSIC_STATE_PLAYING);
    pthread_mutex_unlock(&g_mp.lock);
    return playing;
}

bool music_player_has_deferred(void)
{
    if (!g_mp.initialized)
        return false;
    pthread_mutex_lock(&g_mp.lock);
    bool def = (g_mp.defer_start && g_mp.thread_running);
    pthread_mutex_unlock(&g_mp.lock);
    return def;
}

music_state_t music_player_get_state(void)
{
    if (!g_mp.initialized)
        return MUSIC_STATE_STOPPED;
    pthread_mutex_lock(&g_mp.lock);
    music_state_t st = g_mp.state;
    pthread_mutex_unlock(&g_mp.lock);
    return st;
}

void music_player_get_status(char *buf, size_t size)
{
    if (!buf || size == 0)
        return;
    const char *names[] = { "stopped", "buffering", "deferred", "playing", "paused" };
    pthread_mutex_lock(&g_mp.lock);
    int st = (int)g_mp.state;
    if (st < 0 || st > 4)
        st = 0;
    snprintf(buf, size, "state=%s title=%s played=%llus",
             names[st], g_mp.title[0] ? g_mp.title : "none",
             (unsigned long long)(g_mp.played_ms / 1000));
    pthread_mutex_unlock(&g_mp.lock);
}

bool music_player_take_natural_end(void)
{
    if (!g_mp.initialized)
        return false;
    pthread_mutex_lock(&g_mp.lock);
    bool v = g_mp.natural_end;
    g_mp.natural_end = false;
    pthread_mutex_unlock(&g_mp.lock);
    return v;
}

void music_player_duck(int duration_ms)
{
    if (!g_mp.initialized || duration_ms <= 0)
        return;
    uint64_t until = mp_now_ms() + (uint64_t)duration_ms;
    if (until > g_mp.duck_until_ms)
        g_mp.duck_until_ms = until;
}

void music_player_mark_resume_after_tts(void)
{
    if (!g_mp.initialized)
        return;
    pthread_mutex_lock(&g_mp.lock);
    if (g_mp.state == MUSIC_STATE_PAUSED)
        g_mp.resume_after_tts = true;
    pthread_mutex_unlock(&g_mp.lock);
}

bool music_player_take_resume_after_tts(void)
{
    if (!g_mp.initialized)
        return false;
    pthread_mutex_lock(&g_mp.lock);
    bool v = g_mp.resume_after_tts;
    g_mp.resume_after_tts = false;
    pthread_mutex_unlock(&g_mp.lock);
    return v;
}

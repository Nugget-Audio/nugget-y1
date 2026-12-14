#define _GNU_SOURCE
#include "modd.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <openssl/err.h>
#include <openssl/ssl.h>

static SSL_CTX *g_ssl_ctx = NULL;

void modd_http_init(const char *ca_bundle_path)
{
    if (g_ssl_ctx) return;
    OPENSSL_init_ssl(0, NULL);
    g_ssl_ctx = SSL_CTX_new(TLS_client_method());
    if (!g_ssl_ctx) return;
    if (ca_bundle_path && ca_bundle_path[0] && access(ca_bundle_path, R_OK) == 0) {
        SSL_CTX_load_verify_locations(g_ssl_ctx, ca_bundle_path, NULL);
        SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_PEER, NULL);
    } else {
        SSL_CTX_set_default_verify_paths(g_ssl_ctx);
        SSL_CTX_set_verify(g_ssl_ctx, SSL_VERIFY_NONE, NULL);
    }
}

void modd_http_shutdown(void)
{
    if (g_ssl_ctx) {
        SSL_CTX_free(g_ssl_ctx);
        g_ssl_ctx = NULL;
    }
}

struct hconn {
    int  fd;
    SSL *ssl;
};

static ssize_t hc_write(struct hconn *c, const void *buf, size_t len)
{
    return c->ssl ? SSL_write(c->ssl, buf, (int)len) : send(c->fd, buf, len, MSG_NOSIGNAL);
}

static ssize_t hc_read(struct hconn *c, void *buf, size_t len)
{
    return c->ssl ? SSL_read(c->ssl, buf, (int)len) : recv(c->fd, buf, len, 0);
}

static void hc_close(struct hconn *c)
{
    if (c->ssl) { SSL_shutdown(c->ssl); SSL_free(c->ssl); c->ssl = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
}

static bool parse_url(const char *url, bool *https, char *host, size_t hsz,
                      int *port, char *path, size_t psz)
{
    const char *p = url;
    if (strncmp(p, "https://", 8) == 0) { *https = true; *port = 443; p += 8; }
    else if (strncmp(p, "http://", 7) == 0) { *https = false; *port = 80; p += 7; }
    else return false;

    const char *slash = strchr(p, '/');
    size_t hlen = slash ? (size_t)(slash - p) : strlen(p);
    if (hlen == 0 || hlen >= hsz) return false;
    memcpy(host, p, hlen);
    host[hlen] = '\0';

    char *colon = strchr(host, ':');
    if (colon) {
        *colon = '\0';
        *port = atoi(colon + 1);
    }
    snprintf(path, psz, "%s", slash ? slash : "/");
    return true;
}

static int connect_tcp(const char *host, int port)
{
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    char pstr[16];
    snprintf(pstr, sizeof(pstr), "%d", port);
    if (getaddrinfo(host, pstr, &hints, &res) != 0 || !res) return -1;

    int fd = -1;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        fd = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) continue;
        struct timeval tv = { 12, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        if (connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

bool modd_http_request(const char *method, const char *url,
                       const char *extra_headers,
                       const char *body, size_t body_len,
                       int *out_status, char **out_body, size_t *out_len)
{
    if (out_status) *out_status = 0;
    if (out_body) *out_body = NULL;
    if (out_len) *out_len = 0;
    if (!url || !method) return false;

    char cur_url[1024];
    snprintf(cur_url, sizeof(cur_url), "%s", url);

    for (int redir = 0; redir < 4; redir++) {
        bool https = false;
        char host[256], path[768];
        int port = 80;
        if (!parse_url(cur_url, &https, host, sizeof(host), &port, path, sizeof(path)))
            return false;

        struct hconn c = { -1, NULL };
        c.fd = connect_tcp(host, port);
        if (c.fd < 0) return false;

        if (https) {
            if (!g_ssl_ctx) modd_http_init(NULL);
            c.ssl = SSL_new(g_ssl_ctx);
            if (!c.ssl) { hc_close(&c); return false; }
            SSL_set_fd(c.ssl, c.fd);
            SSL_set_tlsext_host_name(c.ssl, host);
            if (SSL_connect(c.ssl) != 1) { hc_close(&c); return false; }
        }

        char req[4096];
        int rlen = snprintf(req, sizeof(req),
                            "%s %s HTTP/1.1\r\n"
                            "Host: %s\r\n"
                            "User-Agent: NuggetModd/1.0 (Innioasis Y1)\r\n"
                            "Accept: */*\r\n"
                            "Connection: close\r\n",
                            method, path, host);
        if (extra_headers && extra_headers[0])
            rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen, "%s", extra_headers);
        if (body && body_len > 0)
            rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen,
                             "Content-Length: %zu\r\n", body_len);
        rlen += snprintf(req + rlen, sizeof(req) - (size_t)rlen, "\r\n");

        if (hc_write(&c, req, (size_t)rlen) <= 0) { hc_close(&c); return false; }
        if (body && body_len > 0) {
            size_t sent = 0;
            while (sent < body_len) {
                ssize_t w = hc_write(&c, body + sent, body_len - sent);
                if (w <= 0) { hc_close(&c); return false; }
                sent += (size_t)w;
            }
        }

        size_t cap = 16384, len = 0;
        char *raw = (char *)malloc(cap);
        if (!raw) { hc_close(&c); return false; }
        for (;;) {
            if (len + 4096 >= cap) {
                if (cap >= 1024 * 1024) break;
                cap *= 2;
                char *nr = (char *)realloc(raw, cap);
                if (!nr) { free(raw); hc_close(&c); return false; }
                raw = nr;
            }
            ssize_t n = hc_read(&c, raw + len, cap - len - 1);
            if (n <= 0) break;
            len += (size_t)n;
        }
        raw[len] = '\0';
        hc_close(&c);

        char *sep = strstr(raw, "\r\n\r\n");
        if (!sep) { free(raw); return false; }
        *sep = '\0';
        char *bptr = sep + 4;
        size_t blen = len - (size_t)(bptr - raw);

        int status = 0;
        sscanf(raw, "HTTP/%*s %d", &status);
        if (out_status) *out_status = status;

        if ((status == 301 || status == 302 || status == 303 || status == 307 || status == 308)) {
            const char *loc = strcasestr(raw, "\r\nLocation:");
            if (loc) {
                loc += 11;
                while (*loc == ' ' || *loc == '\t') loc++;
                const char *eol = strstr(loc, "\r\n");
                size_t ll = eol ? (size_t)(eol - loc) : strlen(loc);
                if (ll > 0 && ll < sizeof(cur_url)) {
                    memcpy(cur_url, loc, ll);
                    cur_url[ll] = '\0';
                    free(raw);
                    if (status == 303) { method = "GET"; body = NULL; body_len = 0; }
                    continue;
                }
            }
        }

        bool chunked = (strcasestr(raw, "Transfer-Encoding: chunked") != NULL);
        char *res = (char *)malloc(blen + 1);
        if (!res) { free(raw); return false; }
        size_t rsz = 0;
        if (chunked) {
            char *p = bptr;
            char *end = bptr + blen;
            while (p < end) {
                char *crlf = strstr(p, "\r\n");
                if (!crlf) break;
                size_t csz = (size_t)strtoul(p, NULL, 16);
                p = crlf + 2;
                if (csz == 0 || p + csz > end) break;
                memcpy(res + rsz, p, csz);
                rsz += csz;
                p += csz + 2;
            }
        } else {
            memcpy(res, bptr, blen);
            rsz = blen;
        }
        res[rsz] = '\0';
        free(raw);
        if (out_body) *out_body = res;
        else free(res);
        if (out_len) *out_len = rsz;
        return true;
    }
    return false;
}

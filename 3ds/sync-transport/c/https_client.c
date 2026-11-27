// Copyright: Anki 3DS contributors
// License: GNU AGPL, version 3 or later; http://www.gnu.org/licenses/agpl.html

#include "https_client.h"
#include <3ds.h>
#include <curl/curl.h>
#include <malloc.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include "dns.h"
#include <arpa/inet.h>
#include <time.h>

#define CA_FILE "sdmc:/3ds/anki-3ds/cacert.pem"
#define MAX_RESPONSE_BYTES (8u * 1024u * 1024u)

struct ResponseBuffer {
    uint8_t *data;
    size_t size;
    size_t capacity;
    uint64_t deadline;
    uint32_t io_timeout_ms;
    bool timed_out;
    curl_off_t last_download;
    curl_off_t last_upload;
    uint32_t sampled_heap_peak;
    FILE *file;
    const Anki3dsRequestOptions *options;
};

static size_t header_cb(char *data, size_t size, size_t count, void *context) {
    if (size && count > SIZE_MAX / size) return 0;
    size_t bytes = size * count;
    Anki3dsHttpResponse *response = context;
    if (bytes >= 5 && !strncmp(data, "HTTP/", 5)) response->server_time = 0;
    if (bytes > 5 && bytes < 128 && !strncasecmp(data, "Date:", 5)) {
        char value[128];
        memcpy(value, data + 5, bytes - 5);
        value[bytes - 5] = 0;
        time_t date = curl_getdate(value, NULL);
        if (date > 0) response->server_time = (int64_t)date;
    }
    return bytes;
}

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata) {
    if (size && nmemb > SIZE_MAX / size) return 0;
    size_t bytes = size * nmemb;
    struct ResponseBuffer *buf = (struct ResponseBuffer *)userdata;
    
    if (buf->file) {
        if (bytes > buf->options->max_file_bytes - buf->size) return 0;
        size_t written = fwrite(ptr, 1, bytes, buf->file);
        buf->size += written;
        return written;
    }
    if (bytes > MAX_RESPONSE_BYTES - buf->size) return 0;
    if (buf->size + bytes > buf->capacity) {
        size_t new_cap = (buf->capacity == 0) ? 16384 : buf->capacity * 2;
        while (new_cap < buf->size + bytes) {
            new_cap *= 2;
        }
        uint8_t *new_ptr = realloc(buf->data, new_cap);
        if (!new_ptr) return 0;
        buf->data = new_ptr;
        buf->capacity = new_cap;
    }
    
    memcpy(buf->data + buf->size, ptr, bytes);
    buf->size += bytes;
    uint32_t heap = (uint32_t)mallinfo().uordblks;
    if (heap > buf->sampled_heap_peak) buf->sampled_heap_peak = heap;
    return bytes;
}


/* One curl handle kept between requests, so a sync's requests share one
   TCP+TLS connection instead of a fresh handshake each (seconds on a 3DS). */
static CURL *g_easy = NULL;
static bool g_easy_busy = false;
static LightLock g_easy_lock;
static bool g_easy_lock_ready = false;

static CURL *acquire_easy(void) {
    if (!g_easy_lock_ready) { LightLock_Init(&g_easy_lock); g_easy_lock_ready = true; }
    LightLock_Lock(&g_easy_lock);
    CURL *easy = NULL;
    if (!g_easy_busy) {
        if (!g_easy) g_easy = curl_easy_init();
        else curl_easy_reset(g_easy);
        if (g_easy) { g_easy_busy = true; easy = g_easy; }
    }
    LightLock_Unlock(&g_easy_lock);
    return easy ? easy : curl_easy_init();
}

static void release_easy(CURL *easy, bool keep) {
    LightLock_Lock(&g_easy_lock);
    if (easy == g_easy) {
        g_easy_busy = false;
        if (!keep) { curl_easy_cleanup(g_easy); g_easy = NULL; }
    } else {
        curl_easy_cleanup(easy);
    }
    LightLock_Unlock(&g_easy_lock);
}

/* The last address a host resolved to: reused for half an hour, and as a
   fallback whenever a lookup fails. */
static char g_dns_host[256];
static char g_dns_ip[16];
static uint64_t g_dns_at;

/* One line per request in sdmc:/3ds/clamshell/net-log.txt, for diagnosing
   slow or failed syncs on hardware. */
static void net_log(const char *host, const char *path, int rc, const Anki3dsHttpResponse *r,
                    size_t sent, long connects, bool cached_dns) {
    const char *file = "sdmc:/3ds/clamshell/net-log.txt";
    FILE *f = fopen(file, "ab");
    if (!f) return;
    if (ftell(f) > 128 * 1024) { fclose(f); f = fopen(file, "wb"); if (!f) return; }
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    fprintf(f, "%04d-%02d-%02d %02d:%02d:%02d %s%s rc=%d http=%d dns=%llu%s tcp=%llu tls=%llu first=%llu total=%llu sent=%u got=%u new_conn=%ld %s\n",
            t ? t->tm_year + 1900 : 0, t ? t->tm_mon + 1 : 0, t ? t->tm_mday : 0, t ? t->tm_hour : 0,
            t ? t->tm_min : 0, t ? t->tm_sec : 0, host, path, rc, r->http_status,
            (unsigned long long)r->dns_ms, cached_dns ? "(cached)" : "", (unsigned long long)r->tcp_ms,
            (unsigned long long)r->tls_ms, (unsigned long long)r->first_byte_ms, (unsigned long long)r->total_ms,
            (unsigned)sent, (unsigned)r->response_body_len, connects, r->error_msg);
    fclose(f);
}

static int xfer_cb(void *clientp, curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
    (void)dltotal; (void)dlnow; (void)ultotal; (void)ulnow;
    struct ResponseBuffer *buf = (struct ResponseBuffer *)clientp;
    uint32_t heap = (uint32_t)mallinfo().uordblks;
    if (heap > buf->sampled_heap_peak) buf->sampled_heap_peak = heap;
    if (buf->options->cancelled && buf->options->cancelled(buf->options->context)) return 1;
    if (buf->options->progress && buf->options->progress(buf->options->context,
        (uint64_t)(dlnow + ulnow), (uint64_t)(dltotal + ultotal))) return 1;
    if (dlnow != buf->last_download || ulnow != buf->last_upload) {
        buf->last_download = dlnow; buf->last_upload = ulnow;
        buf->deadline = osGetTime() + buf->io_timeout_ms;
    }
    if (osGetTime() >= buf->deadline) {
        buf->timed_out = true;
        return 1; // abort transfer
    }
    return 0;
}

static bool dns_cancel(void *context) {
    const Anki3dsRequestOptions *options = context;
    return options->cancelled && options->cancelled(options->context);
}

int anki_3ds_https_post(
    const char *host,
    const char *path,
    const char *header_anki_sync,
    const uint8_t *body,
    size_t body_len,
    uint32_t timeout_ms,
    uint32_t connect_timeout_ms,
    const Anki3dsRequestOptions *options,
    Anki3dsHttpResponse *out_resp
) {
    if (!out_resp) return -1;
    memset(out_resp, 0, sizeof(*out_resp));
    
    char ip[16] = {0};
    char dns_error[160] = {0};
    
    bool allow_override = false;
#ifdef ANKI_3DS_EMULATOR
    allow_override = true;
#endif
    uint64_t started = osGetTime();
    int dns_rc;
    bool cached_dns = false;
    struct in_addr literal;
    if (inet_aton(host, &literal)) {
        // an IP address, e.g. a sync server on the home network: nothing to look up
        snprintf(ip, sizeof(ip), "%s", host);
        dns_rc = 0;
    } else {
        bool same_host = g_dns_ip[0] && !strcmp(g_dns_host, host);
        if (same_host && osGetTime() - g_dns_at < 30u * 60u * 1000u) {
            snprintf(ip, sizeof(ip), "%s", g_dns_ip);
            dns_rc = 0;
            cached_dns = true;
        } else {
            dns_rc = probe_dns_with_context(host, ip, dns_error, dns_cancel, (void *)options, allow_override);
            if (dns_rc == 0 && strlen(host) < sizeof(g_dns_host)) {
                snprintf(g_dns_host, sizeof(g_dns_host), "%s", host);
                snprintf(g_dns_ip, sizeof(g_dns_ip), "%s", ip);
                g_dns_at = osGetTime();
            } else if (dns_rc != 0 && same_host) {
                snprintf(ip, sizeof(ip), "%s", g_dns_ip);  // the lookup failed: try the last known address
                dns_rc = 0;
                cached_dns = true;
            }
        }
    }
    out_resp->dns_ms = osGetTime() - started;
    if (dns_rc != 0) {
        out_resp->total_ms = out_resp->dns_ms;
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "DNS failed: %s", dns_error);
        net_log(host, path, -2, out_resp, body_len, 0, false);
        return -2;
    }
    
    CURL *easy = acquire_easy();
    if (!easy) {
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "curl_easy_init failed");
        return -3;
    }
    
    char url[512];
    snprintf(url, sizeof(url), "%s://%s:%u%s", options->plain_http ? "http" : "https", host, options->port, path);
    
    char mapping[256];
    snprintf(mapping, sizeof(mapping), "%s:%u:%s", host, options->port, ip);
    
    struct curl_slist *resolve = curl_slist_append(NULL, mapping);
    struct curl_slist *headers = curl_slist_append(NULL, "Content-Type: application/octet-stream");
    if (header_anki_sync && header_anki_sync[0]) {
        char sync_hdr_line[512];
        snprintf(sync_hdr_line, sizeof(sync_hdr_line), "anki-sync: %s", header_anki_sync);
        headers = curl_slist_append(headers, sync_hdr_line);
    }
    
    struct ResponseBuffer rx_buf = {0};
    rx_buf.options = options;
    rx_buf.io_timeout_ms = timeout_ms;
    rx_buf.deadline = osGetTime() + (uint64_t)timeout_ms;
    
    const char *ca_path = options->ca_file;
    FILE *upload = NULL;
    if (options->upload_file) {
        upload = fopen(options->upload_file, "rb");
        if (!upload) { release_easy(easy, false); curl_slist_free_all(headers); curl_slist_free_all(resolve); return -4; }
        if (fseek(upload, 0, SEEK_END) || ftell(upload) < 0) {
            fclose(upload); release_easy(easy, false); curl_slist_free_all(headers); curl_slist_free_all(resolve);
            snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "cannot determine upload size"); return -4;
        }
        body_len = (size_t)ftell(upload);
        if (body_len > options->max_file_bytes) {
            fclose(upload); release_easy(easy, false); curl_slist_free_all(headers); curl_slist_free_all(resolve);
            snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "compressed upload exceeds protocol limit"); return -4;
        }
        rewind(upload);
    }
    if (options->download_file) {
        rx_buf.file = fopen(options->download_file, "wb");
        if (!rx_buf.file) {
            if (upload) fclose(upload);
            release_easy(easy, false); curl_slist_free_all(headers); curl_slist_free_all(resolve); return -4;
        }
    }

    curl_easy_setopt(easy, CURLOPT_URL, url);
    curl_easy_setopt(easy, CURLOPT_HEADERFUNCTION, header_cb);
    curl_easy_setopt(easy, CURLOPT_HEADERDATA, out_resp);
    curl_easy_setopt(easy, CURLOPT_RESOLVE, resolve);
    curl_easy_setopt(easy, CURLOPT_PROTOCOLS_STR, options->plain_http ? "http" : "https");
    curl_easy_setopt(easy, CURLOPT_REDIR_PROTOCOLS_STR, options->plain_http ? "http" : "https");
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(easy, CURLOPT_SSLVERSION, (long)CURL_SSLVERSION_TLSv1_2);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_CAINFO, ca_path);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, (long)connect_timeout_ms);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, 0L);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_BUFFERSIZE, 8192L);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &rx_buf);
    curl_easy_setopt(easy, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(easy, CURLOPT_XFERINFOFUNCTION, xfer_cb);
    curl_easy_setopt(easy, CURLOPT_XFERINFODATA, &rx_buf);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "Anki3DS/1.0");
    
    if (upload) {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_READDATA, upload);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
    } else if (body && body_len > 0) {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDS, (const char *)body);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)body_len);
    } else {
        curl_easy_setopt(easy, CURLOPT_POST, 1L);
        curl_easy_setopt(easy, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)0);
    }
    
    char errbuf[CURL_ERROR_SIZE] = {0};
    curl_easy_setopt(easy, CURLOPT_ERRORBUFFER, errbuf);
    
    CURLcode code = curl_easy_perform(easy);
    curl_off_t tcp_us = 0, tls_us = 0, first_byte_us = 0;
    curl_easy_getinfo(easy, CURLINFO_CONNECT_TIME_T, &tcp_us);
    curl_easy_getinfo(easy, CURLINFO_APPCONNECT_TIME_T, &tls_us);
    curl_easy_getinfo(easy, CURLINFO_STARTTRANSFER_TIME_T, &first_byte_us);
    out_resp->tcp_ms = tcp_us > 0 ? (uint64_t)tcp_us / 1000 : 0;
    out_resp->tls_ms = tls_us > tcp_us ? (uint64_t)(tls_us - tcp_us) / 1000 : 0;
    out_resp->first_byte_ms = first_byte_us > 0 ? (uint64_t)first_byte_us / 1000 : 0;
    out_resp->total_ms = osGetTime() - started;
    if (rx_buf.timed_out) {
        code = CURLE_OPERATION_TIMEDOUT;
        snprintf(errbuf, sizeof(errbuf), "sync I/O timeout");
    }
    out_resp->curl_code = (int)code;
    
    long http_code = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &http_code);
    out_resp->http_status = (int)http_code;
    
    char *redirect_url = NULL;
    curl_easy_getinfo(easy, CURLINFO_REDIRECT_URL, &redirect_url);
    if (redirect_url) {
        snprintf(out_resp->redirect_url, sizeof(out_resp->redirect_url), "%s", redirect_url);
    }
    
    if (code != CURLE_OK) {
        snprintf(out_resp->error_msg, sizeof(out_resp->error_msg), "%s", errbuf[0] ? errbuf : curl_easy_strerror(code));
    }
    
    out_resp->response_body = rx_buf.data;
    out_resp->response_body_len = rx_buf.file ? 0 : rx_buf.size;
    out_resp->response_capacity_peak = rx_buf.capacity;
    out_resp->sampled_heap_peak = rx_buf.sampled_heap_peak;
    
    if (upload) fclose(upload);
    if (rx_buf.file) {
        int flush_result = fflush(rx_buf.file);
        int close_result = fclose(rx_buf.file);
        if (flush_result != 0 || close_result != 0) {
            if (code == CURLE_OK) { code = CURLE_WRITE_ERROR; out_resp->curl_code = code; }
        }
    }
    curl_slist_free_all(headers);
    curl_slist_free_all(resolve);
    long connects = 0;
    curl_easy_getinfo(easy, CURLINFO_NUM_CONNECTS, &connects);
    // a failed transfer may leave the connection in a bad state: start afresh next time
    release_easy(easy, code == CURLE_OK);
    if (code != CURLE_OK && cached_dns) g_dns_at = 0;  // and look the host up again
    int rc = (code == CURLE_OK) ? 0 : (int)code;
    net_log(host, path, rc, out_resp, body_len, connects, cached_dns);
    return rc;
}

void anki_3ds_http_response_free(Anki3dsHttpResponse *resp) {
    if (resp && resp->response_body) {
        free(resp->response_body);
        resp->response_body = NULL;
        resp->response_body_len = 0;
    }
}

uint32_t anki_3ds_transport_heap_used(void) { return (uint32_t)mallinfo().uordblks; }

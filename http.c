#include "http.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_DIGITS 12

/* End of the line whose '\n' is at nl: a bare LF ends a line too, a CR before it is dropped (RFC 2616 19.3). */
static const char *line_end(const char *line, const char *nl)
{
    return nl > line && nl[-1] == '\r' ? nl - 1 : nl;
}

static int name_is(const char *s, size_t len, const char *name)
{
    if (len != strlen(name))
        return 0;
    for (size_t i = 0; i < len; i++)
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)name[i]))
            return 0;
    return 1;
}

/* RFC 7230 token characters. Keeps control bytes such as '\n' out of the method, which is logged. */
static int is_tchar(unsigned char c)
{
    return isalnum(c) || (c != '\0' && strchr("!#$%&'*+-.^_`|~", c) != NULL);
}

static int parse_request_line(const char *line, const char *eol, HttpRequest *req)
{
    const char *sp1 = memchr(line, ' ', (size_t)(eol - line));
    const char *sp2, *ver;
    size_t mlen, plen;

    if (!sp1)
        return -1;
    sp2 = memchr(sp1 + 1, ' ', (size_t)(eol - sp1 - 1));
    if (!sp2)
        return -1;
    mlen = (size_t)(sp1 - line);
    plen = (size_t)(sp2 - sp1 - 1);
    ver = sp2 + 1;
    if (mlen == 0 || mlen >= HTTP_METHOD_MAX || plen == 0 || plen >= HTTP_PATH_MAX)
        return -1;
    if (eol - ver < 6 || strncmp(ver, "HTTP/", 5) != 0)
        return -1;
    for (size_t i = 0; i < mlen; i++)
        if (!is_tchar((unsigned char)line[i]))
            return -1;
    memcpy(req->method, line, mlen);
    req->method[mlen] = '\0';
    memcpy(req->path, sp1 + 1, plen);
    req->path[plen] = '\0';
    req->http11 = !(eol - ver == 8 && memcmp(ver, "HTTP/1.0", 8) == 0);
    return 0;
}

/* RFC 2616 14.20: "100-continue" is the only expectation this server can meet. */
static int expect_value(const char *v, const char *eol)
{
    while (v < eol && (*v == ' ' || *v == '\t'))
        v++;
    while (eol > v && (eol[-1] == ' ' || eol[-1] == '\t'))
        eol--;
    return name_is(v, (size_t)(eol - v), "100-continue") ? 1 : -1;
}

static int parse_content_length(const char *v, const char *eol, long *out)
{
    char digits[MAX_DIGITS + 1];
    size_t n = 0;

    while (v < eol && (*v == ' ' || *v == '\t'))
        v++;
    while (v < eol && isdigit((unsigned char)*v)) {
        if (n == MAX_DIGITS)
            return -1;
        digits[n++] = *v++;
    }
    while (v < eol && (*v == ' ' || *v == '\t'))
        v++;
    if (n == 0 || v != eol)
        return -1;
    digits[n] = '\0';
    *out = atol(digits);
    return 0;
}

int http_parse_head(const char *buf, size_t len, HttpRequest *req)
{
    const char *end = buf + len, *blank = NULL, *nl, *line;

    /* the head ends at the first empty line: "\r\n" or a bare "\n" right after a '\n' */
    for (const char *p = buf; p + 1 < end; p++) {
        if (p[0] == '\n' && (p[1] == '\n' || (p[1] == '\r' && p + 2 < end && p[2] == '\n'))) {
            blank = p + 1;
            break;
        }
    }
    if (!blank)
        return 0;
    req->head_len = (size_t)(blank - buf) + (blank[0] == '\r' ? 2 : 1);
    req->content_length = -1;
    req->has_host = 0;
    req->expect = 0;

    nl = memchr(buf, '\n', (size_t)(blank - buf));
    if (parse_request_line(buf, line_end(buf, nl), req) < 0)
        return -1;

    for (line = nl + 1; line < blank; line = nl + 1) {
        const char *colon, *eol;
        long cl;

        nl = memchr(line, '\n', (size_t)(blank - line));
        eol = line_end(line, nl);
        colon = memchr(line, ':', (size_t)(eol - line));
        if (!colon)
            return -1;
        if (name_is(line, (size_t)(colon - line), "Content-Length")) {
            if (parse_content_length(colon + 1, eol, &cl) < 0)
                return -1;
            if (req->content_length >= 0 && req->content_length != cl)
                return -1;
            req->content_length = cl;
        } else if (name_is(line, (size_t)(colon - line), "Host")) {
            req->has_host = 1;
        } else if (name_is(line, (size_t)(colon - line), "Expect") && req->expect >= 0) {
            req->expect = expect_value(colon + 1, eol);
        }
    }
    return 1;
}

const char *http_reason(int status)
{
    switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 411: return "Length Required";
    case 413: return "Payload Too Large";
    case 417: return "Expectation Failed";
    case 422: return "Unprocessable Entity";
    case 501: return "Not Implemented";
    case 503: return "Service Unavailable";
    default:  return "Error";
    }
}

size_t http_build_response(char *out, size_t cap, int status, const char *body,
                           size_t body_len, time_t now)
{
    char date[64];
    int head;
    /* ponytail: gmtime() is not thread-safe; each worker is a single-threaded process */
    struct tm *tm = gmtime(&now);

    if (!tm || strftime(date, sizeof date, "%a, %d %b %Y %H:%M:%S GMT", tm) == 0)
        return 0;
    head = snprintf(out, cap,
                    "HTTP/1.1 %d %s\r\n"
                    "Date: %s\r\n"
                    "Content-Type: text/plain\r\n"
                    "Content-Length: %lu\r\n"
                    "Connection: close\r\n"
                    "\r\n",
                    status, http_reason(status), date, (unsigned long)body_len);
    if (head < 0 || (size_t)head + body_len > cap)
        return 0;
    memcpy(out + head, body, body_len);
    return (size_t)head + body_len;
}

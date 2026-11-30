/*
 * Solves every puzzle file in a directory through the HTTPS server: C connections
 * at a time, every answer checked, each solution written to OUTDIR under the
 * puzzle's file name. Prints how many were solved and the wall time.
 *
 *   ./client [-h host] [-p port] [-c conns] [-k cafile] [-o outdir] DIR
 *
 * The server closes connections beyond its PROCESSES (40) unanswered, so keep
 * C at or below that; a request closed unanswered is retried.
 */
#include <errno.h>
#include <dirent.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RESP_MAX 16384
#define MAX_THREADS 1024
#define GRID_MAX (64 * 65)
#define TRIES 10

typedef struct {
    char *name;         /* file name inside DIR */
    char *req;
    size_t req_len;
    const char *puzzle; /* the body: n rows of n symbols, each ending in '\n' */
    int n;
} Job;

static const char *SYMS = "123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz@#$";
static Job *jobs;
static size_t njobs;
static atomic_size_t next_job, ok_count;
static atomic_int reported;
static struct sockaddr_in server;
static SSL_CTX *ctx;
static const char *host = "localhost", *outdir = "solutions";

static void fail(const Job *j, const char *why)
{
    if (atomic_fetch_add(&reported, 1) < 10)
        fprintf(stderr, "%s: %.*s\n", j->name, (int)strcspn(why, "\r\n"), why);
}

static int answer_ok(const Job *j, const char *a, size_t len)
{
    int n = j->n, box = 1;
    uint64_t row[64] = {0}, col[64] = {0}, bx[64] = {0};

    while ((box + 1) * (box + 1) <= n)
        box++;
    if (n > 64 || len != (size_t)n * (size_t)(n + 1))
        return 0;
    for (int r = 0; r < n; r++) {
        if (a[r * (n + 1) + n] != '\n')
            return 0;
        for (int c = 0; c < n; c++) {
            size_t i = (size_t)r * (size_t)(n + 1) + (size_t)c;
            const char *p = strchr(SYMS, a[i]);
            uint64_t bit;
            int k = (r / box) * box + c / box;

            if (!p || a[i] == '\0' || p - SYMS >= n)
                return 0;
            if (j->puzzle[i] != '0' && j->puzzle[i] != a[i])
                return 0;
            bit = (uint64_t)1 << (p - SYMS);
            if ((row[r] | col[c] | bx[k]) & bit)
                return 0;
            row[r] |= bit;
            col[c] |= bit;
            bx[k] |= bit;
        }
    }
    return 1;
}

static int save(const Job *j, const char *body, size_t len)
{
    char path[4096];
    FILE *f;
    int ok = 0;

    snprintf(path, sizeof path, "%s/%s", outdir, j->name);
    f = fopen(path, "wb");
    if (f) {
        ok = fwrite(body, 1, len, f) == len;
        ok = fclose(f) == 0 && ok;
    }
    if (!ok)
        perror(path);
    return ok;
}

/* Once the server's Finished is in, cork: our Finished and the request then leave in one segment. */
static void cork_after_server_finished(int write_p, int version, int type, const void *msg, size_t len,
                                       SSL *ssl, void *arg)
{
    int on = 1;

    (void)version, (void)arg;
    if (!write_p && type == SSL3_RT_HANDSHAKE && len > 0 && *(const unsigned char *)msg == SSL3_MT_FINISHED &&
        setsockopt(SSL_get_fd(ssl), IPPROTO_TCP, TCP_CORK, &on, sizeof on) < 0)
        perror("setsockopt TCP_CORK");
}

/*
 * 1 solved and saved, 0 the server answered with an error or a wrong grid, -1 no answer (retried).
 * *sess is the thread's TLS session: resumed here, replaced by the ticket this connection brings.
 */
static int one(const Job *j, char *buf, int last_try, SSL_SESSION **sess)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0), on = 1, res = -1;
    size_t have = 0;
    SSL *ssl = NULL;
    const char *body;

    if (fd < 0) {
        perror("socket");
        return -1;
    }
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on) < 0)
        perror("setsockopt TCP_NODELAY");
    if (connect(fd, (struct sockaddr *)&server, sizeof server) < 0) {
        fail(j, strerror(errno)); /* refused: nothing listens there, retrying will not help */
        res = 0;
        goto out;
    }
    if (!(ssl = SSL_new(ctx)))
        goto out;
    SSL_set_fd(ssl, fd);
    SSL_set_tlsext_host_name(ssl, host);
    SSL_set1_host(ssl, host);
    if (*sess)
        SSL_set_session(ssl, *sess); /* the first connection verified the certificate; resuming skips it */
    if (SSL_connect(ssl) <= 0) {
        long v = SSL_get_verify_result(ssl);

        if (v != X509_V_OK) { /* a certificate problem will not go away by retrying */
            fail(j, X509_verify_cert_error_string(v));
            res = 0;
        }
        goto out;
    }
    if (SSL_write(ssl, j->req, (int)j->req_len) <= 0)
        goto out;
    if (setsockopt(fd, IPPROTO_TCP, TCP_CORK, &(int){ 0 }, sizeof(int)) < 0) /* send Finished + request now */
        perror("setsockopt TCP_CORK");
    for (;;) {
        int n = SSL_read(ssl, buf + have, (int)(RESP_MAX - 1 - have));

        if (n <= 0) {
            /* clean close_notify: count ours as sent too, else SSL_free voids the session for resumption */
            if (SSL_get_error(ssl, n) == SSL_ERROR_ZERO_RETURN)
                SSL_set_shutdown(ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
            break;
        }
        have += (size_t)n;
        if (have == RESP_MAX - 1)
            break;
    }
    {
        SSL_SESSION *fresh = SSL_get1_session(ssl); /* carries the ticket read with the reply */

        if (fresh && SSL_SESSION_is_resumable(fresh)) {
            SSL_SESSION_free(*sess);
            *sess = fresh;
        } else {
            SSL_SESSION_free(fresh);
        }
    }
    if (have == 0) /* closed unanswered: every worker was busy */
        goto out;
    buf[have] = '\0';
    res = 0;
    body = strstr(buf, "\r\n\r\n");
    if (strncmp(buf, "HTTP/1.1 200 ", 13) != 0 || !body) {
        fail(j, buf);
        goto out;
    }
    body += 4;
    if (!answer_ok(j, body, have - (size_t)(body - buf)))
        fail(j, "wrong answer");
    else
        res = save(j, body, have - (size_t)(body - buf));
out:
    if (res < 0 && last_try)
        fail(j, "closed without an answer on every try");
    SSL_free(ssl);
    close(fd);
    return res;
}

static void *run(void *arg)
{
    char *buf = malloc(RESP_MAX);
    SSL_SESSION *sess = NULL;

    (void)arg;
    if (!buf) {
        perror("malloc");
        return NULL;
    }
    for (;;) {
        size_t i = atomic_fetch_add(&next_job, 1);
        int res = -1;

        if (i >= njobs)
            break;
        for (int t = 1; res < 0 && t <= TRIES; t++) {
            if (t > 1)
                nanosleep(&(struct timespec){ 0, 10L * 1000 * 1000 * t }, NULL);
            res = one(&jobs[i], buf, t == TRIES, &sess);
        }
        if (res > 0)
            atomic_fetch_add(&ok_count, 1);
    }
    SSL_SESSION_free(sess);
    free(buf);
    return NULL;
}

/* Builds the request for one puzzle file; the body is the grid without '\r' and with exactly one final '\n'. */
static int load_job(Job *j, const char *path, const char *name, int port)
{
    char grid[GRID_MAX + 2];
    size_t len = 0;
    int ch;
    FILE *f = fopen(path, "rb");

    if (!f) {
        perror(path);
        return -1;
    }
    while ((ch = getc(f)) != EOF && len < GRID_MAX)
        if (ch != '\r')
            grid[len++] = (char)ch;
    fclose(f);
    while (len > 0 && grid[len - 1] == '\n')
        len--;
    grid[len++] = '\n';
    grid[len] = '\0';
    j->name = strdup(name);
    j->n = (int)strcspn(grid, "\n");
    j->req = malloc(len + 256);
    if (!j->name || !j->req) {
        perror("malloc");
        exit(1);
    }
    j->req_len = (size_t)sprintf(j->req,
                                 "POST /solve HTTP/1.1\r\nHost: %s:%d\r\nContent-Type: text/plain\r\n"
                                 "Accept: text/plain\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                                 host, port, len);
    j->puzzle = j->req + j->req_len;
    memcpy(j->req + j->req_len, grid, len);
    j->req_len += len;
    return 0;
}

static void load_dir(const char *dir, int port)
{
    DIR *d = opendir(dir);
    struct dirent *e;
    size_t cap = 1024;

    jobs = malloc(cap * sizeof *jobs);
    if (!d || !jobs) {
        perror(dir);
        exit(1);
    }
    while ((e = readdir(d))) {
        char path[4096];
        struct stat st;

        if (e->d_name[0] == '.')
            continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (stat(path, &st) < 0 || !S_ISREG(st.st_mode))
            continue;
        if (njobs == cap) {
            Job *more = realloc(jobs, (cap *= 2) * sizeof *jobs);

            if (!more) {
                perror("realloc");
                exit(1);
            }
            jobs = more;
        }
        if (load_job(&jobs[njobs], path, e->d_name, port) == 0)
            njobs++;
    }
    closedir(d);
}

int main(int argc, char **argv)
{
    int port = 4433, threads = 40, opt;
    const char *cafile = "certs/cert.pem", *dir;
    struct addrinfo hints = {0}, *ai;
    pthread_t tid[MAX_THREADS];
    struct timespec t0, t1;
    struct stat in, out;
    double secs;

    while ((opt = getopt(argc, argv, "h:p:c:k:o:")) != -1) {
        switch (opt) {
        case 'h': host = optarg; break;
        case 'p': port = atoi(optarg); break;
        case 'c': threads = atoi(optarg); break;
        case 'k': cafile = optarg; break;
        case 'o': outdir = optarg; break;
        default: threads = 0; break; /* reported as a usage error below */
        }
    }
    if (optind != argc - 1 || threads < 1 || threads > MAX_THREADS || port < 1 || port > 65535) {
        fprintf(stderr, "usage: %s [-h host] [-p port] [-c 1..%d] [-k cafile] [-o outdir] DIR\n", argv[0],
                MAX_THREADS);
        return 2;
    }
    dir = argv[optind];
    if (mkdir(outdir, 0755) < 0 && errno != EEXIST) {
        perror(outdir);
        return 1;
    }
    if (stat(dir, &in) == 0 && stat(outdir, &out) == 0 && in.st_dev == out.st_dev && in.st_ino == out.st_ino) {
        fprintf(stderr, "the output directory must not be the puzzle directory\n");
        return 2;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) /* a rejected connection must fail one request, not kill us */
        perror("signal");
    load_dir(dir, port);

    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &ai) != 0) {
        fprintf(stderr, "cannot resolve %s\n", host);
        return 1;
    }
    server = *(struct sockaddr_in *)ai->ai_addr;
    server.sin_port = htons((unsigned short)port);
    freeaddrinfo(ai);

    ctx = SSL_CTX_new(TLS_client_method());
    if (!ctx || SSL_CTX_load_verify_locations(ctx, cafile, NULL) != 1) {
        fprintf(stderr, "cannot load the server certificate %s (./run.sh creates it while the server runs)\n", cafile);
        return 1;
    }
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    /* one X25519 key share: OpenSSL 3.5's default also computes an ML-KEM share, ~20% of the client's time */
    SSL_CTX_set1_groups_list(ctx, "X25519:P-256");
    SSL_CTX_set_read_ahead(ctx, 1); /* one read() per burst instead of record header + body */
    SSL_CTX_set_msg_callback(ctx, cork_after_server_finished);
    SSL_CTX_clear_options(ctx, SSL_OP_ENABLE_MIDDLEBOX_COMPAT);

    clock_gettime(CLOCK_MONOTONIC, &t0);
    if ((size_t)threads > njobs)
        threads = njobs ? (int)njobs : 1;
    for (int i = 0; i < threads; i++) {
        if (pthread_create(&tid[i], NULL, run, NULL) != 0) {
            perror("pthread_create");
            return 1;
        }
    }
    for (int i = 0; i < threads; i++)
        pthread_join(tid[i], NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);

    secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    printf("%zu/%zu solved in %.2f s (%.0f req/s), solutions in %s/\n", (size_t)ok_count, njobs, secs,
           secs > 0 ? (double)njobs / secs : 0.0, outdir);
    return ok_count == njobs ? 0 : 1;
}

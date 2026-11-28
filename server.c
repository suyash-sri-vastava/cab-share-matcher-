/*
 * CAB-SHARE MATCHER  -  FOCP Assignment
 *
 * Problem: Hostel and college are far apart and buses run on fixed timings.
 * Students leaving early, arriving late, or heading to the Railway Station /
 * Airport end up paying full cab fare alone. This program matches students
 * with overlapping departure windows, groups up to 4 per cab, suggests a
 * common departure time, and splits the fare.
 *
 * Plain C (standard library + Linux sockets + file handling). No frameworks.
 *
 * Build:  gcc -O2 -Wall -Wextra -o cabshare server.c
 * Run  :  ./cabshare          then open http://localhost:8080
 */

#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/file.h>
#include <netinet/in.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* ================= EDIT THIS PART ================= */
#define TEAM_NAME "Team Name Here"
static const char *MEMBERS[][2] = {
    /* { "Member name",   "Scholar number" }, */
    {"Suyash Shrivastava",   "26U010054"},
    {"Rohan Sharma",   "26U010029"},
    {"Abhishek Anand", "26U010056"},
};
/* ================================================== */

#define N_MEMBERS     (sizeof MEMBERS / sizeof MEMBERS[0])
#define MAX_RIDES     64
#define MAX_CAB_SIZE  4
#define EXPIRY_SECS   (12 * 3600)
#define DATA_FILE     "/tmp/focp_cab_rides.dat"
#define DATA_MAGIC    0x43414231u
#define REQ_MAX       8192
#define PAGE_MAX      65536

static const char *ROUTES[] = {
    "Hostel to College",
    "College to Hostel",
    "Hostel to Railway Station",
    "Railway Station to Hostel",
    "Hostel to Airport",
    "Airport to Hostel"
};
#define N_ROUTES ((int)(sizeof ROUTES / sizeof ROUTES[0]))

static const int DEFAULT_FARE[] = { 240, 240, 360, 360, 600, 600 };

typedef struct {
    int    id;
    char   name[32];
    int    route;
    int    earliest_min; /* minutes from 00:00 (0..1439) */
    int    latest_min;   /* minutes from 00:00 (0..1439) */
    int    fare;         /* estimated total cab fare in INR */
    char   contact[48];
    time_t created_at;
} Ride;

typedef struct {
    unsigned int magic;
    int          next_id;
    int          count;
    Ride         rides[MAX_RIDES];
} RideStore;

/* ---------- String-builder ---------- */
typedef struct { char data[PAGE_MAX]; size_t len; } Buf;

static void bprintf(Buf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    if (b->len < sizeof b->data - 1) {
        int n = vsnprintf(b->data + b->len, sizeof b->data - b->len, fmt, ap);
        if (n > 0) {
            b->len += (size_t)n;
            if (b->len > sizeof b->data - 1) b->len = sizeof b->data - 1;
        }
    }
    va_end(ap);
}

static void bescape(Buf *b, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
            case '&':  bprintf(b, "&amp;");  break;
            case '<':  bprintf(b, "&lt;");   break;
            case '>':  bprintf(b, "&gt;");   break;
            case '"':  bprintf(b, "&quot;"); break;
            case '\'': bprintf(b, "&#39;");  break;
            default:   bprintf(b, "%c", *s);
        }
    }
}

/* ---------- Form & time parsing ---------- */
static void url_decode(char *s)
{
    char *o = s;
    while (*s) {
        if (*s == '+') {
            *o++ = ' ';
            s++;
        } else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char hex[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(hex, NULL, 16);
            s += 3;
        } else {
            *o++ = *s++;
        }
    }
    *o = '\0';
}

static int form_get(const char *body, const char *key, char *out, size_t outsz)
{
    size_t klen = strlen(key);
    const char *p = body;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
            p += klen + 1;
            size_t n = strcspn(p, "&");
            if (n >= outsz) n = outsz - 1;
            memcpy(out, p, n);
            out[n] = '\0';
            url_decode(out);
            return 1;
        }
        p = strchr(p, '&');
        if (p) p++;
    }
    out[0] = '\0';
    return 0;
}

static void trim_copy(char *dst, size_t dstsz, const char *src)
{
    while (isspace((unsigned char)*src)) src++;
    size_t len = strlen(src);
    while (len > 0 && isspace((unsigned char)src[len - 1])) len--;
    if (len >= dstsz) len = dstsz - 1;
    memcpy(dst, src, len);
    dst[len] = '\0';
}

static int parse_int(const char *text, int lo, int hi, int *result)
{
    if (!text || !*text) return 0;
    char *end;
    long v = strtol(text, &end, 10);
    while (isspace((unsigned char)*end)) end++;
    if (text == end || *end != '\0' || v < lo || v > hi) return 0;
    *result = (int)v;
    return 1;
}

static int parse_time_hhmm(const char *text, int *mins)
{
    if (!text || strlen(text) != 5 || text[2] != ':') return 0;
    if (!isdigit((unsigned char)text[0]) || !isdigit((unsigned char)text[1]) ||
        !isdigit((unsigned char)text[3]) || !isdigit((unsigned char)text[4])) return 0;
    int hh = (text[0] - '0') * 10 + (text[1] - '0');
    int mm = (text[3] - '0') * 10 + (text[4] - '0');
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) return 0;
    *mins = hh * 60 + mm;
    return 1;
}

static void fmt_time(int mins, char *out, size_t outsz)
{
    int hh = (mins / 60) % 24;
    int mm = mins % 60;
    const char *ampm = hh >= 12 ? "PM" : "AM";
    int h12 = hh % 12;
    if (h12 == 0) h12 = 12;
    snprintf(out, outsz, "%d:%02d %s", h12, mm, ampm);
}

/* ---------- File-backed storage with flock ---------- */
static void prune_expired(RideStore *st, time_t now)
{
    int keep = 0;
    for (int i = 0; i < st->count; i++) {
        if (now - st->rides[i].created_at <= EXPIRY_SECS) {
            st->rides[keep++] = st->rides[i];
        }
    }
    st->count = keep;
}

static void load_store(RideStore *st)
{
    memset(st, 0, sizeof *st);
    st->magic = DATA_MAGIC;
    st->next_id = 1;

    FILE *fp = fopen(DATA_FILE, "rb");
    if (!fp) return;
    flock(fileno(fp), LOCK_SH);
    RideStore tmp;
    if (fread(&tmp, sizeof tmp, 1, fp) == 1 && tmp.magic == DATA_MAGIC &&
        tmp.count >= 0 && tmp.count <= MAX_RIDES) {
        *st = tmp;
    }
    flock(fileno(fp), LOCK_UN);
    fclose(fp);
    prune_expired(st, time(NULL));
}

static void save_store(const RideStore *st)
{
    FILE *fp = fopen(DATA_FILE, "wb");
    if (!fp) return;
    flock(fileno(fp), LOCK_EX);
    fwrite(st, sizeof *st, 1, fp);
    fflush(fp);
    flock(fileno(fp), LOCK_UN);
    fclose(fp);
}

static void add_ride_to_store(const char *name, int route, int e_min, int l_min,
                              int fare, const char *contact)
{
    FILE *fp = fopen(DATA_FILE, "r+b");
    if (!fp) fp = fopen(DATA_FILE, "w+b");
    if (!fp) return;
    flock(fileno(fp), LOCK_EX);

    RideStore st;
    memset(&st, 0, sizeof st);
    st.magic = DATA_MAGIC;
    st.next_id = 1;

    RideStore tmp;
    if (fread(&tmp, sizeof tmp, 1, fp) == 1 && tmp.magic == DATA_MAGIC &&
        tmp.count >= 0 && tmp.count <= MAX_RIDES) {
        st = tmp;
    }
    prune_expired(&st, time(NULL));

    if (st.count >= MAX_RIDES) {
        memmove(&st.rides[0], &st.rides[1], sizeof(Ride) * (MAX_RIDES - 1));
        st.count = MAX_RIDES - 1;
    }

    Ride *r = &st.rides[st.count++];
    memset(r, 0, sizeof *r);
    r->id = st.next_id++;
    snprintf(r->name, sizeof r->name, "%s", name);
    r->route = route;
    r->earliest_min = e_min;
    r->latest_min = l_min;
    r->fare = fare > 0 ? fare : DEFAULT_FARE[route];
    snprintf(r->contact, sizeof r->contact, "%s", contact);
    r->created_at = time(NULL);

    rewind(fp);
    fwrite(&st, sizeof st, 1, fp);
    fflush(fp);
    flock(fileno(fp), LOCK_UN);
    fclose(fp);
}

static void delete_ride_by_id(int id)
{
    FILE *fp = fopen(DATA_FILE, "r+b");
    if (!fp) return;
    flock(fileno(fp), LOCK_EX);
    RideStore st;
    if (fread(&st, sizeof st, 1, fp) == 1 && st.magic == DATA_MAGIC &&
        st.count >= 0 && st.count <= MAX_RIDES) {
        int keep = 0;
        for (int i = 0; i < st.count; i++) {
            if (st.rides[i].id != id) st.rides[keep++] = st.rides[i];
        }
        st.count = keep;
        rewind(fp);
        fwrite(&st, sizeof st, 1, fp);
        fflush(fp);
    }
    flock(fileno(fp), LOCK_UN);
    fclose(fp);
}

static void load_demo_rides(void)
{
    static const struct {
        const char *name; int route; int e_min; int l_min; int fare; const char *contact;
    } DEMO[] = {
        { "Aarav",  0,  9*60+15,  9*60+45, 240, "WA: 98110-44210" },
        { "Riya",   0,  9*60+30, 10*60+ 0, 240, "@riya_hostel3"   },
        { "Kabir",  0,  9*60+20,  9*60+50, 240, "Room B-204"      },
        { "Neha",   1, 16*60+ 0, 16*60+45, 240, "WA: 97550-11820" },
        { "Vikram", 1, 16*60+30, 17*60+10, 260, "@vikram_cse"     },
        { "Ananya", 2, 18*60+ 0, 18*60+45, 360, "WA: 99260-77301" },
        { "Rohan",  2, 18*60+20, 19*60+ 0, 360, "Room A-112"      },
        { "Meera",  4,  5*60+30,  6*60+15, 600, "@meera_mtech"    },
    };
    RideStore st;
    memset(&st, 0, sizeof st);
    st.magic = DATA_MAGIC;
    st.next_id = 1;
    time_t now = time(NULL);
    int n = (int)(sizeof DEMO / sizeof DEMO[0]);
    for (int i = 0; i < n; i++) {
        Ride *r = &st.rides[st.count++];
        r->id = st.next_id++;
        snprintf(r->name, sizeof r->name, "%s", DEMO[i].name);
        r->route = DEMO[i].route;
        r->earliest_min = DEMO[i].e_min;
        r->latest_min = DEMO[i].l_min;
        r->fare = DEMO[i].fare;
        snprintf(r->contact, sizeof r->contact, "%s", DEMO[i].contact);
        r->created_at = now;
    }
    save_store(&st);
}

/* ---------- Sorting & Cab-Matching Logic ---------- */
static void sort_rides_by_time(Ride arr[], int n)
{
    for (int i = 0; i < n - 1; i++) {
        for (int j = 0; j < n - 1 - i; j++) {
            if (arr[j].earliest_min > arr[j + 1].earliest_min ||
                (arr[j].earliest_min == arr[j + 1].earliest_min &&
                 arr[j].latest_min > arr[j + 1].latest_min)) {
                Ride tmp = arr[j];
                arr[j] = arr[j + 1];
                arr[j + 1] = tmp;
            }
        }
    }
}

/* ---------- HTML rendering ---------- */
static void page_start(Buf *b, const char *title)
{
    bprintf(b,
        "<!DOCTYPE html><html lang=\"en\"><head><meta charset=\"utf-8\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
        "<title>%s</title><style>"
        "*{box-sizing:border-box}"
        "body{font-family:system-ui,Arial,sans-serif;margin:0;background:#f3f5f9;color:#1c2333}"
        ".wrap{max-width:780px;margin:0 auto;padding:16px}"
        ".team{background:#0f4c5c;color:#fff;border-radius:14px;padding:18px;margin-bottom:16px}"
        ".team h1{margin:0 0 4px;font-size:1.5rem}"
        ".team p{margin:0 0 10px;opacity:.9}"
        ".team table{width:100%%;border-collapse:collapse;font-size:.95rem}"
        ".team th,.team td{text-align:left;padding:5px 0;border-top:1px solid rgba(255,255,255,.25)}"
        ".card{background:#fff;border-radius:14px;padding:16px;margin-bottom:16px;box-shadow:0 1px 4px rgba(0,0,0,.08)}"
        "h2{margin:0 0 10px;font-size:1.15rem}"
        ".grid{display:grid;grid-template-columns:1fr 1fr;gap:10px;margin-bottom:10px}"
        "@media(max-width:560px){.grid{grid-template-columns:1fr}}"
        "label{display:block;font-size:.82rem;color:#4b5563;font-weight:600;margin-bottom:4px}"
        "input,select{width:100%%;padding:9px 10px;border:1px solid #c5cbd8;border-radius:8px;font-size:.96rem;background:#fff}"
        ".btn-row{display:flex;flex-wrap:wrap;gap:8px;margin-top:12px}"
        "button,.btn{display:inline-block;background:#0f4c5c;color:#fff;border:0;border-radius:9px;"
        "padding:10px 16px;font-size:.95rem;text-decoration:none;cursor:pointer}"
        ".btn-sec{background:#64748b}.btn-danger{background:#b91c1c}.btn-sm{padding:4px 9px;font-size:.8rem;border-radius:6px}"
        ".tabs{display:flex;flex-wrap:wrap;gap:6px;margin-bottom:12px}"
        ".tab{padding:6px 12px;border-radius:999px;background:#e2e8f0;color:#1e293b;text-decoration:none;font-size:.85rem}"
        ".tab.active{background:#0f4c5c;color:#fff;font-weight:600}"
        ".cab{border:1px solid #d1d5db;border-left:5px solid #0f7b3f;border-radius:10px;padding:12px;margin-bottom:12px;background:#f9fafb}"
        ".cab.solo{border-left-color:#d97706}"
        ".cab-head{display:flex;flex-wrap:wrap;justify-content:space-between;align-items:center;gap:8px;margin-bottom:8px}"
        ".badge{display:inline-block;padding:3px 9px;border-radius:999px;font-size:.78rem;font-weight:700}"
        ".b-ok{background:#dcfce7;color:#166534}.b-wait{background:#fef3c7;color:#92400e}"
        "table.res{width:100%%;border-collapse:collapse;font-size:.9rem}"
        ".res th{text-align:left;font-size:.78rem;color:#5b6478;padding:5px 4px}"
        ".res td{padding:7px 4px;border-top:1px solid #e3e7ef;vertical-align:middle}"
        ".small{font-size:.85rem;color:#5b6478}"
        ".err{background:#fee2e2;color:#991b1b;padding:10px 12px;border-radius:8px;margin-bottom:12px;font-size:.92rem}"
        ".ok{background:#dcfce7;color:#166534;padding:10px 12px;border-radius:8px;margin-bottom:12px;font-size:.92rem}"
        "</style></head><body><div class=\"wrap\">", title);

    bprintf(b, "<div class=\"team\"><h1>");
    bescape(b, TEAM_NAME);
    bprintf(b, "</h1><p>FOCP Assignment &mdash; Campus Cab-Share Matcher</p>"
               "<table><tr><th>Member</th><th>Scholar No.</th></tr>");
    for (size_t i = 0; i < N_MEMBERS; i++) {
        bprintf(b, "<tr><td>");
        bescape(b, MEMBERS[i][0]);
        bprintf(b, "</td><td>");
        bescape(b, MEMBERS[i][1]);
        bprintf(b, "</td></tr>");
    }
    bprintf(b, "</table></div>");
}

static void page_end(Buf *b)
{
    bprintf(b, "<p class=\"small\">Written in pure C (sockets + file handling). Rides auto-expire 12 hours after posting.</p></div></body></html>");
}

static void build_home(Buf *b, int filter_route, const char *err_msg, const char *ok_msg)
{
    RideStore st;
    load_store(&st);

    page_start(b, "Cab-Share Matcher");

    bprintf(b,
        "<div class=\"card\"><h2>The Problem</h2>"
        "<p>Our hostel and college are far apart and buses run on fixed schedules. "
        "When you need to leave early, arrive late, or catch a train/flight, a solo cab is expensive. "
        "Post your flexible departure window below&mdash;the app groups up to <b>4 riders</b> with "
        "overlapping windows, suggests a common departure time, and splits the fare.</p></div>");

    if (err_msg && err_msg[0]) bprintf(b, "<div class=\"err\">%s</div>", err_msg);
    if (ok_msg && ok_msg[0])   bprintf(b, "<div class=\"ok\">%s</div>", ok_msg);

    /* Post ride form */
    bprintf(b,
        "<form class=\"card\" method=\"POST\" action=\"/add\">"
        "<h2>Post Your Ride Window</h2>"
        "<div class=\"grid\">"
        "<div><label for=\"name\">Your First Name</label>"
        "<input id=\"name\" name=\"name\" maxlength=\"30\" placeholder=\"e.g. Aarav\" required></div>"
        "<div><label for=\"route\">Route / Direction</label>"
        "<select id=\"route\" name=\"route\">");
    for (int i = 0; i < N_ROUTES; i++) {
        bprintf(b, "<option value=\"%d\"%s>", i, (filter_route == i) ? " selected" : "");
        bescape(b, ROUTES[i]);
        bprintf(b, " (est. &#8377;%d)</option>", DEFAULT_FARE[i]);
    }
    bprintf(b,
        "</select></div>"
        "<div><label for=\"earliest\">Earliest Departure</label>"
        "<input id=\"earliest\" name=\"earliest\" type=\"time\" value=\"09:15\" required></div>"
        "<div><label for=\"latest\">Latest Departure</label>"
        "<input id=\"latest\" name=\"latest\" type=\"time\" value=\"09:45\" required></div>"
        "<div><label for=\"contact\">Contact (WhatsApp / Telegram / Room)</label>"
        "<input id=\"contact\" name=\"contact\" maxlength=\"45\" placeholder=\"e.g. @aarav_h2 or Room B-204\" required></div>"
        "<div><label for=\"fare\">Cab Fare &#8377; (optional, uses route default if blank)</label>"
        "<input id=\"fare\" name=\"fare\" type=\"number\" min=\"0\" max=\"10000\" placeholder=\"e.g. 240\"></div>"
        "</div>"
        "<div class=\"btn-row\">"
        "<button type=\"submit\">Find &amp; Post Ride</button>"
        "<button type=\"submit\" formaction=\"/demo\" formnovalidate class=\"btn-sec\">Load Example Rides</button>"
        "<button type=\"submit\" formaction=\"/clear\" formnovalidate class=\"btn-danger\">Clear All</button>"
        "</div></form>");

    /* Route filter tabs */
    bprintf(b, "<div class=\"card\"><h2>Matched Cab Groups (%d active ride%s)</h2><div class=\"tabs\">",
            st.count, st.count == 1 ? "" : "s");
    bprintf(b, "<a class=\"tab%s\" href=\"/\">All Routes</a>", filter_route == -1 ? " active" : "");
    for (int i = 0; i < N_ROUTES; i++) {
        bprintf(b, "<a class=\"tab%s\" href=\"/?route=%d\">", filter_route == i ? " active" : "", i);
        bescape(b, ROUTES[i]);
        bprintf(b, "</a>");
    }
    bprintf(b, "</div>");

    int total_groups = 0;
    for (int rt = 0; rt < N_ROUTES; rt++) {
        if (filter_route != -1 && filter_route != rt) continue;

        Ride list[MAX_RIDES];
        int n = 0;
        for (int i = 0; i < st.count; i++) {
            if (st.rides[i].route == rt) list[n++] = st.rides[i];
        }
        if (n == 0) continue;

        sort_rides_by_time(list, n);

        int used[MAX_RIDES] = {0};
        for (int i = 0; i < n; i++) {
            if (used[i]) continue;
            used[i] = 1;

            int grp[MAX_CAB_SIZE];
            int gcnt = 0;
            grp[gcnt++] = i;
            int g_start = list[i].earliest_min;
            int g_end   = list[i].latest_min;
            int cab_fare = list[i].fare;

            for (int j = i + 1; j < n && gcnt < MAX_CAB_SIZE; j++) {
                if (used[j]) continue;
                int ov_start = g_start > list[j].earliest_min ? g_start : list[j].earliest_min;
                int ov_end   = g_end   < list[j].latest_min   ? g_end   : list[j].latest_min;
                if (ov_start <= ov_end) {
                    used[j] = 1;
                    grp[gcnt++] = j;
                    g_start = ov_start;
                    g_end   = ov_end;
                    if (list[j].fare > cab_fare) cab_fare = list[j].fare;
                }
            }

            total_groups++;
            int mid = (g_start + g_end) / 2;
            char s_buf[16], e_buf[16], m_buf[16];
            fmt_time(g_start, s_buf, sizeof s_buf);
            fmt_time(g_end,   e_buf, sizeof e_buf);
            fmt_time(mid,     m_buf, sizeof m_buf);
            int per_person = (cab_fare + gcnt - 1) / gcnt;

            bprintf(b, "<div class=\"cab%s\"><div class=\"cab-head\"><div><b>",
                    gcnt == 1 ? " solo" : "");
            bescape(b, ROUTES[rt]);
            bprintf(b, "</b> &middot; Suggested Leave: <b>%s</b> "
                       "<span class=\"small\">(overlap %s &ndash; %s)</span></div>"
                       "<div><span class=\"badge %s\">%d/%d rider%s &middot; &#8377;%d/person</span></div></div>",
                    m_buf, s_buf, e_buf,
                    gcnt >= 2 ? "b-ok" : "b-wait",
                    gcnt, MAX_CAB_SIZE, gcnt == 1 ? "" : "s", per_person);

            bprintf(b, "<table class=\"res\"><tr><th>Rider</th><th>Window</th><th>Contact</th><th></th></tr>");
            for (int k = 0; k < gcnt; k++) {
                Ride *r = &list[grp[k]];
                char r1[16], r2[16];
                fmt_time(r->earliest_min, r1, sizeof r1);
                fmt_time(r->latest_min,   r2, sizeof r2);
                bprintf(b, "<tr><td>");
                bescape(b, r->name);
                bprintf(b, "</td><td>%s &ndash; %s</td><td>", r1, r2);
                bescape(b, r->contact);
                bprintf(b, "</td><td style=\"text-align:right\">"
                           "<form method=\"POST\" action=\"/delete\" style=\"display:inline\">"
                           "<input type=\"hidden\" name=\"id\" value=\"%d\">"
                           "<button type=\"submit\" class=\"btn-sec btn-sm\">Remove</button></form></td></tr>",
                        r->id);
            }
            bprintf(b, "</table><p class=\"small\" style=\"margin:6px 0 0\">Total cab fare: &#8377;%d split %d way%s.</p></div>",
                    cab_fare, gcnt, gcnt == 1 ? "" : "s");
        }
    }

    if (total_groups == 0) {
        bprintf(b, "<p class=\"small\">No active rides for this filter yet. Post a ride above or click <b>Load Example Rides</b>.</p>");
    }
    bprintf(b, "</div>");
    page_end(b);
}

/* ---------- HTTP server ---------- */
static void send_all(int fd, const char *data, size_t len)
{
    while (len > 0) {
        ssize_t n = send(fd, data, len, MSG_NOSIGNAL);
        if (n <= 0) return;
        data += n;
        len  -= (size_t)n;
    }
}

static void respond(int fd, const char *status, const char *ctype, const char *body, size_t len)
{
    char head[256];
    int n = snprintf(head, sizeof head,
        "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        status, ctype, len);
    send_all(fd, head, (size_t)n);
    send_all(fd, body, len);
}

static void handle_client(int fd)
{
    static char req[REQ_MAX + 1];
    size_t got = 0;
    char *hdr_end = NULL;

    while (got < REQ_MAX && !hdr_end) {
        ssize_t n = recv(fd, req + got, REQ_MAX - got, 0);
        if (n <= 0) return;
        got += (size_t)n;
        req[got] = '\0';
        hdr_end = strstr(req, "\r\n\r\n");
    }
    if (!hdr_end) return;
    size_t body_off = (size_t)(hdr_end - req) + 4;

    char method[8] = "", path[256] = "";
    sscanf(req, "%7s %255s", method, path);

    size_t content_len = 0;
    char *cl = strcasestr(req, "Content-Length:");
    if (cl && cl < hdr_end) content_len = (size_t)atol(cl + 15);
    if (body_off + content_len > REQ_MAX) {
        static const char msg[] = "Request too large";
        respond(fd, "413 Payload Too Large", "text/plain", msg, sizeof msg - 1);
        return;
    }
    while (got < body_off + content_len) {
        ssize_t n = recv(fd, req + got, REQ_MAX - got, 0);
        if (n <= 0) break;
        got += (size_t)n;
    }
    req[got] = '\0';
    const char *body = req + body_off;

    static Buf page;
    page.len = 0;
    const char *html = "text/html; charset=utf-8";

    if (strcmp(method, "GET") == 0 && strcmp(path, "/health") == 0) {
        respond(fd, "200 OK", "text/plain", "ok", 2);
    } else if (strcmp(method, "GET") == 0 && path[0] == '/' && (path[1] == '\0' || path[1] == '?')) {
        int filter = -1;
        char *rq = strstr(path, "route=");
        if (rq) {
            int val = -1;
            if (parse_int(rq + 6, 0, N_ROUTES - 1, &val)) filter = val;
        }
        build_home(&page, filter, NULL, NULL);
        respond(fd, "200 OK", html, page.data, page.len);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/add") == 0) {
        char raw_name[64], raw_contact[64], route_s[16], e_s[16], l_s[16], fare_s[16];
        char name[32], contact[48];
        form_get(body, "name", raw_name, sizeof raw_name);
        form_get(body, "contact", raw_contact, sizeof raw_contact);
        form_get(body, "route", route_s, sizeof route_s);
        form_get(body, "earliest", e_s, sizeof e_s);
        form_get(body, "latest", l_s, sizeof l_s);
        form_get(body, "fare", fare_s, sizeof fare_s);

        trim_copy(name, sizeof name, raw_name);
        trim_copy(contact, sizeof contact, raw_contact);

        int route = 0, e_min = 0, l_min = 0, fare = 0;
        if (name[0] == '\0' || contact[0] == '\0') {
            build_home(&page, -1, "Please enter your name and contact details.", NULL);
        } else if (!parse_int(route_s, 0, N_ROUTES - 1, &route)) {
            build_home(&page, -1, "Invalid route selected.", NULL);
        } else if (!parse_time_hhmm(e_s, &e_min) || !parse_time_hhmm(l_s, &l_min)) {
            build_home(&page, route, "Please enter valid times in HH:MM format.", NULL);
        } else if (e_min > l_min) {
            build_home(&page, route, "Earliest departure cannot be after latest departure.", NULL);
        } else {
            if (fare_s[0] != '\0' && !parse_int(fare_s, 0, 10000, &fare)) {
                build_home(&page, route, "Fare must be a whole number between 0 and 10000.", NULL);
            } else {
                add_ride_to_store(name, route, e_min, l_min, fare, contact);
                build_home(&page, route, NULL, "Ride posted and matched below!");
            }
        }
        respond(fd, "200 OK", html, page.data, page.len);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/demo") == 0) {
        load_demo_rides();
        build_home(&page, -1, NULL, "Loaded 8 example rides across Hostel-College, Station, and Airport.");
        respond(fd, "200 OK", html, page.data, page.len);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/clear") == 0) {
        RideStore empty;
        memset(&empty, 0, sizeof empty);
        empty.magic = DATA_MAGIC;
        empty.next_id = 1;
        save_store(&empty);
        build_home(&page, -1, NULL, "All rides cleared.");
        respond(fd, "200 OK", html, page.data, page.len);
    } else if (strcmp(method, "POST") == 0 && strcmp(path, "/delete") == 0) {
        char id_s[16];
        int id = 0;
        form_get(body, "id", id_s, sizeof id_s);
        if (parse_int(id_s, 1, 1000000, &id)) delete_ride_by_id(id);
        build_home(&page, -1, NULL, "Ride removed.");
        respond(fd, "200 OK", html, page.data, page.len);
    } else {
        static const char nf[] = "404 - page not found";
        respond(fd, "404 Not Found", "text/plain", nf, sizeof nf - 1);
    }
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    const char *port_env = getenv("PORT");
    int port = port_env ? atoi(port_env) : 8080;

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family      = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port        = htons((unsigned short)port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof addr) < 0) { perror("bind"); return 1; }
    if (listen(srv, 32) < 0) { perror("listen"); return 1; }
    printf("Cab-Share Matcher running on port %d\n", port);
    fflush(stdout);

    for (;;) {
        int fd = accept(srv, NULL, NULL);
        if (fd < 0) continue;

        struct timeval tv = { 5, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

        pid_t pid = fork();
        if (pid == 0) {
            close(srv);
            handle_client(fd);
            close(fd);
            _exit(0);
        }
        if (pid < 0) handle_client(fd);
        close(fd);
    }
}

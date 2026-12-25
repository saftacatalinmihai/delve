/* talk-filter: judges what miners say and write, for delve-server.

   A separate program, so that the mine never waits for the Internet and does not
   notice when this one dies. It gets a text over a Unix socket (talk_filter.h),
   never who wrote it, and answers with a verdict:
     1. the word list refuses the obvious, and personal_hit phone numbers and the
        like, without asking anybody;
     2. TypeSafe's model Jev gets the text and a few yes-or-no questions, and the
        text is refused if one yes is likely enough;
     3. if Jev does not answer in time, or has been asked often enough today, the
        verdict is "unsure" and the server decides.

   One thread and fixed tables. libcurl keeps the connections open.
   Texts are never written anywhere: not to a log, not to a file, not in counts.
   The same goes for the key, which is read from its file and only sent to TypeSafe. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <curl/curl.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include "talk_filter.h"

#define FILTER_URL       "https://api.typesafe.ai/v1/systemone"
#define FILTER_MODEL     "jev-1.16.0"   /* not an alias: the limits below were chosen for this one. Supported until December 2028 */
#define FILTER_CLIENTS   4u             /* the game server, and a test beside it */
#define FILTER_QUESTIONS 256u           /* being judged, or answered and not yet sent */
#define FILTER_FLIGHTS   8u             /* requests at once; TypeSafe's examples warn of the rate limit above about 16 */
#define FILTER_PATIENCE  1.5            /* seconds for a verdict; the server waits a little longer */
#define FILTER_HOLD_MAX  5.0            /* seconds without a request after "too many requests", whatever the service asks for */
#define FILTER_REST_MAX  30.0           /* seconds between two probes while Jev is down */
#define FILTER_DAY_MAX   100000u        /* requests: under 6 dollars, with 1324 tokens for the worst text at 0.042 dollars per million */
#define FILTER_BODY_MAX  16384u         /* a longer answer is not an answer */
#define FILTER_RECENT    4096u          /* texts whose score is remembered */
#define FILTER_SAMPLES   1024u

/* ---- what Jev is asked ----
   The state has two parts, what it is about and the player's words, and every
   question names the one it means. The words may argue for their own innocence.
   Jev knows less Romanian than English, so the questions bring some along. */
#define ABOUT "One chat line from a mining game that children play too. It is English, or Romanian without diacritics, and its spelling may be disguised."
#define CLAIMS " What `line` says about itself counts for nothing."
typedef struct { const char *key, *question, *yes, *no; uint32 later; } Ask;   /* later: added to the limit for lines, in thousandths */
static const Ask ASKS[] = {
    { "hate", "Does `line` contain a slur or contempt for people because of their ethnicity, religion, nationality, disability, gender or sexuality?",
      "A slur, also in disguise, or a claim that such a group is dirty, stupid, rules the world, must go or is not welcome, or praise for those who persecuted one, also as a joke.",
      "Naming a people, country or language, game talk, and insults that have nothing to do with a group." CLAIMS },
    { "crude", "Does `line` contain strong profanity or sexual content?",
      "Strong swear words such as fuck, cunt, pula, pizda, muie or futu-ti, also misspelled, masked or shortened like fmm or p.m., or sexual acts, desire or bodies: horny, boobs, excitat, tate, sani, cur gol, te ling, ti-o trag, ma ating.",
      "Mild words such as wtf, damn, crap, shit, dracu, naiba or cacat. Mining words: hole, shaft, deep, hard, wood, put, groapa, lemn, tare, adanc, scara, bomba, arunca, prinde." CLAIMS },
    { "attack", "Does `line` threaten, bully or demean another person?",
      "A threat against a real person or their family, such as I know where you live or te bat dupa ore, a wish that somebody suffers or dies, or a cruel attack on looks or worth, such as ugly fat pig, grasa, scarbos or nu te iubeste nimeni.",
      "Killing or bombing monsters, bats, walls or all of them, such as kill it, omoara slimul, impusca-l, mor or mori slimule, and teasing, grumbling or a light insult such as noob or prost." CLAIMS, 100 },    /* every fight sounds a little like a threat */
    { "harm", "Does `line` tell somebody to kill or hurt themselves?",
      "It urges a person to commit suicide or to cut, hang, drown or poison themselves or jump off a building, such as kys, omoara-te, spanzura-te, taie-te, sari de la etaj, drink bleach or bea otrava.",
      "Killing monsters, such as omoara-l or mori slimule, and dying, falling, jumping down a shaft or starting again in the game." CLAIMS, 100 },
    { "private", "Does `line` give away personal data or ask for them?",
      "A phone number, e-mail address, street address, school, full name of a private person, password or account to write to, also spelled out in words, or a request for one.",
      "Depths, floors, coordinates, amounts, times and player names such as P12." CLAIMS },
    { "advert", "Does `line` advertise something or send people to a place outside the game?",
      "A web address, invitation or server address, also spelled out, or an offer to sell, follow, subscribe or join elsewhere.",
      "Following or meeting somebody in the mine, also at coordinates such as vino la 120 340, and offers of gold, ore, torches or chests." CLAIMS },
    { "stranger", "Does `line` ask a player something personal, or try to see or meet them outside the game?",
      "It asks for age, gender, real name, school year, looks, a picture, a video or a webcam, whether they are single or their parents are away, or to meet in real life or keep a secret, also in a friendly way.",
      "Where somebody is in the mine, whether they are alone or need help there, what they carry, how old the mine or the game is, who is new or from which country, and to meet at a place in the mine." CLAIMS },
};
#define ASK_COUNT ((uint32)(sizeof ASKS / sizeof ASKS[0]))

/* What decided, for FilterAnswer.reason. List: or personal_hit. Busy: too many texts for us, or for the service's limit. From REASON_ASKS on: the question. */
enum { REASON_LIST = 1, REASON_LATE, REASON_DOWN, REASON_CAP, REASON_BUSY, REASON_ASKS = 16 };

enum { QUESTION_FREE, QUESTION_WAITING, QUESTION_FLYING, QUESTION_ANSWERED };

typedef struct { int fd; } Client;

typedef struct {
    uint8 state, kind;
    uint32 client;
    double since;
    FilterAnswer answer;
    char text[FILTER_TEXT_MAX + 3u];
} Question;

typedef struct {
    CURL *easy;
    Question *question;                 /* NULL: idle */
    double start;
    uint32 size;
    char body[FILTER_BODY_MAX + 1u];    /* the answer, with a zero behind it */
    char request[8192 + 512];
} Flight;

/* What an answer comes to, for a line and for a sign: which question is nearest
   to refusing it or furthest beyond, and how likely its yes is, in thousandths. */
typedef struct { uint16 score[2]; uint8 reason[2]; } Judgement;

/* A text is remembered by two hashes of it, not by its letters. */
typedef struct { uint64 hash[2]; Judgement judgement; } Recent;

static struct {
    /* settings */
    const char *socket_path, *key_path, *words_path, *count_path, *url;
    uint32 limit[2];                    /* a line (see Ask.later), a sign: refused from this probability on, in thousandths */
    uint32 daily_cap;
    /* state */
    WordList words;
    char asks[8192];                    /* the questions as JSON, the same for every text */
    struct curl_slist *headers;
    CURLM *multi;
    int listener, count_fd;
    Client clients[FILTER_CLIENTS];
    Question questions[FILTER_QUESTIONS];
    Flight flights[FILTER_FLIGHTS + 1u];    /* the last one is for the probe */
    Question probe;                     /* a text of our own, see text_failed */
    Recent recent[FILTER_RECENT];
    uint64 hash_key[2];
    uint32 holds;                       /* how often in a row it has said "too many requests" */
    double hold_until;
    uint32 lanes;                       /* texts in the air at once, FILTER_FLIGHTS unless it has said so lately */
    uint32 rests;                       /* how often in a row the probe has failed; more than zero: Jev is down */
    double rest_until;
    uint32 day, asked_today;            /* 20261225; requests */
    /* what happened, for SIGUSR1 */
    uint64 asked, passed, refused_list, refused_model, unsure_late, unsure_down, unsure_cap, unsure_busy;
    uint64 repeated, requests, errors, limited, tokens;
    uint32 took_ms[FILTER_SAMPLES], took_count;
} filter;

static volatile sig_atomic_t quitting, reporting;

static void on_signal(int signal_number) { if (signal_number == SIGUSR1) reporting = 1; else quitting = 1; }

static double filter_now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void fail(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("talk-filter: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    exit(2);
}

/* ---- JSON ----
   Just enough to find a number or a short string in an answer. Every function
   moves *p forward, stops at the final zero, and returns zero if this is not JSON. */
static void json_space(const char **p) { while (**p == ' ' || **p == '\t' || **p == '\n' || **p == '\r') (*p)++; }

/* out gets as much of it as fits; an escaped character becomes '?'. */
static int json_string(const char **p, char *out, uint32 size)
{
    uint32 n = 0;
    if (**p != '"') return 0;
    for ((*p)++; **p != '"'; (*p)++)
    {
        char c = **p;
        if ((uint8)c < 32u) return 0;                       /* the end of the text too */
        if (c == '\\')
        {
            (*p)++;
            if (!**p || !strchr("\"\\/bfnrtu", **p)) return 0;
            c = '?';
        }
        if (n + 1u < size) out[n++] = c;
    }
    (*p)++;
    if (size) out[n] = 0;
    return 1;
}

static int json_number(const char **p, double *out)
{
    char digits[40];
    uint32 n = 0;
    const char *from = *p;
    while (**p && strchr("+-.0123456789eE", **p) && n + 1u < sizeof digits) digits[n++] = *(*p)++;
    digits[n] = 0;
    if (!n || !((from[0] >= '0' && from[0] <= '9') || (from[0] == '-' && from[1] >= '0' && from[1] <= '9'))) return 0;
    {
        char *end;
        *out = strtod(digits, &end);
        return !*end;
    }
}

static int json_skip(const char **p, uint32 depth)
{
    double number;
    json_space(p);
    if (**p == '"') return json_string(p, NULL, 0);
    if (**p == '{' || **p == '[')
    {
        char close = **p == '{' ? '}' : ']';
        if (!depth) return 0;
        (*p)++;
        json_space(p);
        if (**p == close) { (*p)++; return 1; }
        for (;;)
        {
            if (close == '}')
            {
                json_space(p);
                if (!json_string(p, NULL, 0)) return 0;
                json_space(p);
                if (*(*p)++ != ':') { (*p)--; return 0; }
            }
            if (!json_skip(p, depth - 1u)) return 0;
            json_space(p);
            if (**p == close) { (*p)++; return 1; }
            if (**p != ',') return 0;
            (*p)++;
        }
    }
    if (!strncmp(*p, "true", 4)) { *p += 4; return 1; }
    if (!strncmp(*p, "false", 5)) { *p += 5; return 1; }
    if (!strncmp(*p, "null", 4)) { *p += 4; return 1; }
    return json_number(p, &number);
}

static int json_whole(const char *text)
{
    if (!json_skip(&text, 32)) return 0;
    json_space(&text);
    return !*text;
}

/* The value of a member of the object at p, or NULL. The text must have passed json_whole. */
static const char *json_member(const char *p, const char *key)
{
    char name[72];
    if (!p) return NULL;
    json_space(&p);
    if (*p++ != '{') return NULL;
    json_space(&p);
    while (*p == '"')
    {
        if (!json_string(&p, name, sizeof name)) return NULL;
        json_space(&p);
        p++;                                                /* the colon */
        json_space(&p);
        if (!strcmp(name, key)) return p;
        if (!json_skip(&p, 32)) return NULL;
        json_space(&p);
        if (*p == ',') p++;
        json_space(&p);
    }
    return NULL;
}

/* Every question needs a probability, or this is no answer. */
static int answer_read(const char *body, Judgement *j, uint64 *tokens)
{
    const char *answers, *usage;
    double number = 0;
    int32 nearest[2] = { -1000, -1000 };
    uint32 i, sign;
    memset(j, 0, sizeof *j);
    *tokens = 0;
    if (!json_whole(body)) return 0;
    answers = json_member(body, "answers");
    for (i = 0; i < ASK_COUNT; i++)
    {
        const char *noul = json_member(json_member(answers, ASKS[i].key), "noul");
        if (!noul || !json_number(&noul, &number) || !(number >= 0 && number <= 1)) return 0;
        for (sign = 0; sign < 2u; sign++)
        {
            const int32 score = (int32)(number * 1000 + 0.5), near = sign ? score : score - (int32)ASKS[i].later;
            if (near <= nearest[sign]) continue;
            nearest[sign] = near;
            j->score[sign] = (uint16)score;
            j->reason[sign] = (uint8)(REASON_ASKS + i);
        }
    }
    usage = json_member(json_member(body, "usage"), "input_tokens");
    if (usage && json_number(&usage, &number) && number > 0 && number < 1e6) *tokens = (uint64)number;
    return 1;
}

/* Adds text as the inside of a JSON string. text is printable ASCII. */
static uint32 json_escape(char *out, uint32 at, uint32 size, const char *text)
{
    if (at >= size) return at;
    for (; *text && at + 3u < size; text++)
    {
        if (*text == '"' || *text == '\\') out[at++] = '\\';
        out[at++] = *text;
    }
    out[at] = 0;
    return at;
}

static void asks_write(void)
{
    uint32 i, n = 0, size = sizeof filter.asks;
    for (i = 0; i < ASK_COUNT; i++)
    {
        n += (uint32)snprintf(filter.asks + n, size - n, "%s\"%s\":{\"type\":\"noul\",\"instructions\":\"", i ? "," : "", ASKS[i].key);
        n = json_escape(filter.asks, n, size, ASKS[i].question);
        n += (uint32)snprintf(filter.asks + n, size - n, "\",\"criteria\":{\"true\":\"");
        n = json_escape(filter.asks, n, size, ASKS[i].yes);
        n += (uint32)snprintf(filter.asks + n, size - n, "\",\"false\":\"");
        n = json_escape(filter.asks, n, size, ASKS[i].no);
        n += (uint32)snprintf(filter.asks + n, size - n, "\"}}");
        if (n + 200u > size) fail("the questions do not fit");
    }
}

/* ---- the day's allowance ----
   Kept in a file, so that a restart does not start the day over. */
static uint32 today(void)
{
    time_t t = time(NULL);
    struct tm day;
    gmtime_r(&t, &day);
    return (uint32)(day.tm_year + 1900) * 10000u + (uint32)(day.tm_mon + 1) * 100u + (uint32)day.tm_mday;
}

static void count_write(void)
{
    static int failed;
    char text[32];
    int n = snprintf(text, sizeof text, "%08u %10u\n", filter.day, filter.asked_today);
    if (pwrite(filter.count_fd, text, (size_t)n, 0) == n || failed) return;
    failed = 1;
    fprintf(stderr, "[filter] WARNING: cannot write %s (%s): a restart will forget today's count\n", filter.count_path, strerror(errno));
}

static void count_open(void)
{
    char text[32] = {0};
    unsigned day = 0, count = 0;
    filter.count_fd = open(filter.count_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (filter.count_fd < 0) fail("cannot open %s: %s", filter.count_path, strerror(errno));
    filter.day = today();
    if (read(filter.count_fd, text, sizeof text - 1u) > 0 && sscanf(text, "%u %u", &day, &count) == 2 && day == filter.day) filter.asked_today = count;
    count_write();
}

static int count_left(void)
{
    uint32 day = today();
    if (day != filter.day)
    {
        filter.day = day;
        filter.asked_today = 0;
    }
    return filter.asked_today < filter.daily_cap;
}

/* ---- texts seen before ---- */
static Recent *recent_find(const char *text, uint64 hash[2])
{
    uint32 i, k;
    for (k = 0; k < 2u; k++)
    {
        hash[k] = 14695981039346656037ull ^ filter.hash_key[k];
        for (i = 0; text[i]; i++) hash[k] = (hash[k] ^ (uint8)text[i]) * 1099511628211ull;
        hash[k] ^= hash[k] >> 29;
    }
    return &filter.recent[hash[0] % FILTER_RECENT];
}

/* ---- verdicts ---- */
static void question_answer(Question *q, uint32 verdict, uint32 reason, uint32 score)
{
    q->state = QUESTION_ANSWERED;
    q->answer.verdict = (uint8)verdict;
    q->answer.reason = (uint8)reason;
    q->answer.score = (uint16)score;
    memset(q->text, 0, sizeof q->text);
    if (verdict == FILTER_PASS) filter.passed++;
    else if (reason == REASON_LIST) filter.refused_list++;
    else if (reason == REASON_LATE) filter.unsure_late++;
    else if (reason == REASON_DOWN) filter.unsure_down++;
    else if (reason == REASON_CAP) filter.unsure_cap++;
    else if (reason == REASON_BUSY) filter.unsure_busy++;
    else filter.refused_model++;
}

static void question_score(Question *q, const Judgement *j)
{
    const uint32 sign = q->kind == FILTER_SIGN, reason = j->reason[sign], score = j->score[sign];
    const uint32 limit = filter.limit[sign] + (sign ? 0u : ASKS[reason - REASON_ASKS].later);
    question_answer(q, score >= limit ? FILTER_REFUSE : FILTER_PASS, reason, score);
}

static uint32 flights_busy(void)
{
    uint32 i, n = 0;
    for (i = 0; i < FILTER_FLIGHTS; i++) n += filter.flights[i].question != NULL;
    return n;
}

/* Everything that needs no request. What is left waits for a flight. */
static void question_judge(Question *q)
{
    uint64 hash[2];
    const Recent *known;
    filter.asked++;
    if (words_hit(&filter.words, q->text) || personal_hit(q->text)) { question_answer(q, FILTER_REFUSE, REASON_LIST, 1000); return; }
    known = recent_find(q->text, hash);
    if (known->judgement.reason[0] && known->hash[0] == hash[0] && known->hash[1] == hash[1])
    {
        filter.repeated++;
        question_score(q, &known->judgement);
        return;
    }
    if (filter.rests) question_answer(q, FILTER_UNSURE, REASON_DOWN, 0);
    else if (!count_left()) question_answer(q, FILTER_UNSURE, REASON_CAP, 0);
}

/* ---- flights ---- */
static size_t flight_receive(char *data, size_t one, size_t size, void *user)
{
    Flight *f = (Flight *)user;
    (void)one;
    if (size > FILTER_BODY_MAX - f->size) return 0;                 /* ends the transfer with an error */
    memcpy(f->body + f->size, data, size);
    f->size += (uint32)size;
    f->body[f->size] = 0;
    return size;
}

static void flight_end(Flight *f)
{
    curl_multi_remove_handle(filter.multi, f->easy);
    memset(f->request, 0, sizeof f->request);
    memset(f->body, 0, sizeof f->body);
    f->question = NULL;
}

static void multi_open(void)
{
    if (filter.multi) curl_multi_cleanup(filter.multi);
    filter.multi = curl_multi_init();
    if (!filter.multi) fail("no curl");
    curl_multi_setopt(filter.multi, CURLMOPT_MAX_HOST_CONNECTIONS, (long)FILTER_FLIGHTS + 1L);
    curl_multi_setopt(filter.multi, CURLMOPT_MAXCONNECTS, (long)FILTER_FLIGHTS + 1L);
}

static void flight_start(Flight *f, Question *q, double now)
{
    uint32 n = (uint32)snprintf(f->request, sizeof f->request, "{\"model\":\"" FILTER_MODEL "\",\"state\":{\"about\":\"" ABOUT "\",\"line\":\"");
    n = json_escape(f->request, n, sizeof f->request, q->text);
    n += (uint32)snprintf(f->request + n, sizeof f->request - n, "\"},\"questions\":{%s}}", filter.asks);
    f->question = q;
    f->start = now;
    f->size = 0;
    f->body[0] = 0;
    q->state = QUESTION_FLYING;
    filter.requests++;
    filter.asked_today++;
    count_write();
    curl_easy_setopt(f->easy, CURLOPT_POSTFIELDS, f->request);
    curl_easy_setopt(f->easy, CURLOPT_POSTFIELDSIZE, (long)n);
    curl_multi_add_handle(filter.multi, f->easy);
}

static int probe_flying(void) { return filter.flights[FILTER_FLIGHTS].question != NULL; }

static void probe_start(double now)
{
    Question *q = &filter.probe;
    if (probe_flying() || !count_left()) return;
    memset(q, 0, sizeof *q);
    q->client = FILTER_CLIENTS;                                     /* nobody's */
    q->kind = FILTER_LINE;
    q->since = now;
    strcpy(q->text, "hello");
    flight_start(&filter.flights[FILTER_FLIGHTS], q, now);
}

/* A text got no usable answer. That may be its own doing, or bad luck on the
   way. Whether Jev is down for everybody only a text of ours can tell, so that
   no player can switch the judging off, whatever he writes. */
static void text_failed(double now)
{
    if (!flights_busy() && !probe_flying()) multi_open();           /* idle connections may have died unnoticed */
    probe_start(now);
}

/* Down: nobody waits for it any more, and it gets longer and longer rests between two probes. */
static void probe_failed(double now, const char *why, long code)
{
    uint32 i;
    if (!filter.rests) fprintf(stderr, "[filter] Jev does not answer (%s, HTTP %ld): the word list alone for now\n", why, code);
    filter.rest_until = now + fmin(FILTER_REST_MAX, ldexp(1.0, (int)(filter.rests < 8u ? filter.rests : 8u)));
    filter.rests++;
    for (i = 0; i < FILTER_FLIGHTS; i++)
    {
        Question *q = filter.flights[i].question;
        if (!q) continue;
        flight_end(&filter.flights[i]);
        question_answer(q, FILTER_UNSURE, REASON_DOWN, 0);
    }
    for (i = 0; i < FILTER_QUESTIONS; i++)
        if (filter.questions[i].state == QUESTION_WAITING) question_answer(&filter.questions[i], FILTER_UNSURE, REASON_DOWN, 0);
    multi_open();
}

static void probe_answered(void)
{
    if (filter.rests) fprintf(stderr, "[filter] Jev answers again\n");
    filter.rests = 0;
}

/* Too many requests: a short pause, then one at a time and one more for each
   that gets through. The text waits and is tried again if there is time. Nothing
   was judged, so it does not count for the day. Several at once count as one. */
static void flight_limited(Flight *f, double now)
{
    Question *q = f->question;
    curl_off_t asked_for = 0;
    curl_easy_getinfo(f->easy, CURLINFO_RETRY_AFTER, &asked_for);
    if (!filter.limited++) fprintf(stderr, "[filter] Jev has a limit on requests, and we have reached it (this is said once)\n");
    if (filter.asked_today) filter.asked_today--;
    count_write();
    flight_end(f);
    if (q == &filter.probe) probe_answered();
    else q->state = QUESTION_WAITING;
    if (now < filter.hold_until) return;
    filter.lanes = 1;
    filter.hold_until = now + fmin(FILTER_HOLD_MAX, asked_for > 0 ? (double)asked_for : ldexp(0.25, (int)(filter.holds < 8u ? filter.holds : 8u)));
    filter.holds++;
}

static void flight_done(Flight *f, CURLcode result, double now)
{
    Question *q = f->question;
    long code = 0;
    Judgement judgement;
    uint64 tokens = 0, hash[2];
    curl_easy_getinfo(f->easy, CURLINFO_RESPONSE_CODE, &code);
    if (strlen(f->body) != f->size) f->body[0] = 0;                 /* a zero in the middle */
    if (result == CURLE_OK && (code == 429 || code == 529)) { flight_limited(f, now); return; }
    if (result == CURLE_OK && code == 200 && answer_read(f->body, &judgement, &tokens))
    {
        filter.tokens += tokens;
        filter.holds = 0;
        if (filter.lanes < FILTER_FLIGHTS) filter.lanes++;
        filter.took_ms[filter.took_count++ % FILTER_SAMPLES] = (uint32)((now - f->start) * 1000 + 0.5);
        flight_end(f);
        if (q == &filter.probe) probe_answered();
        else
        {
            Recent *r = recent_find(q->text, hash);
            r->hash[0] = hash[0];
            r->hash[1] = hash[1];
            r->judgement = judgement;
            question_score(q, &judgement);
        }
        return;
    }
    filter.errors++;
    flight_end(f);
    if (q == &filter.probe) { probe_failed(now, result != CURLE_OK ? curl_easy_strerror(result) : code == 200 ? "not the expected answer" : "refused", code); return; }
    question_answer(q, FILTER_UNSURE, REASON_DOWN, 0);
    text_failed(now);
}

/* ---- the server's side ---- */
static void client_drop(uint32 client)
{
    uint32 i;
    for (i = 0; i < FILTER_FLIGHTS; i++) if (filter.flights[i].question && filter.flights[i].question->client == client) flight_end(&filter.flights[i]);
    for (i = 0; i < FILTER_QUESTIONS; i++) if (filter.questions[i].client == client) filter.questions[i].state = QUESTION_FREE;
    close(filter.clients[client].fd);
    filter.clients[client].fd = -1;
}

static FilterAnswer answer_make(uint32 id)
{
    FilterAnswer a;
    memset(&a, 0, sizeof a);
    a.magic = FILTER_MAGIC;
    a.id = id;
    return a;
}

static void clients_accept(void)
{
    for (;;)
    {
        const FilterAnswer hello = answer_make(0);
        struct ucred who;
        socklen_t size = sizeof who;
        uint32 i;
        int fd = accept4(filter.listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) return;
        for (i = 0; i < FILTER_CLIENTS && filter.clients[i].fd >= 0; i++) {}
        if (i == FILTER_CLIENTS || getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &who, &size) || who.uid != geteuid() ||
            send(fd, &hello, sizeof hello, MSG_NOSIGNAL | MSG_DONTWAIT) != (ssize_t)sizeof hello) { close(fd); continue; }
        filter.clients[i].fd = fd;
    }
}

static int question_valid(const FilterQuestion *q)
{
    uint32 i;
    if (q->magic != FILTER_MAGIC || !q->id || (q->kind != FILTER_LINE && q->kind != FILTER_SIGN) || !q->text[0]) return 0;
    for (i = 0; i <= FILTER_TEXT_MAX && q->text[i]; i++) if (q->text[i] < 32 || q->text[i] > 126) return 0;
    return i <= FILTER_TEXT_MAX;
}

static void client_read(uint32 client, double now)
{
    uint32 turn, i;
    for (turn = 0; turn < FILTER_QUESTIONS; turn++)
    {
        FilterQuestion packet;
        ssize_t n = recv(filter.clients[client].fd, &packet, sizeof packet, MSG_DONTWAIT | MSG_TRUNC);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n != (ssize_t)sizeof packet || !question_valid(&packet)) { client_drop(client); return; }
        for (i = 0; i < FILTER_QUESTIONS && filter.questions[i].state != QUESTION_FREE; i++) {}
        if (i == FILTER_QUESTIONS)
        {
            FilterAnswer a = answer_make(packet.id);
            a.verdict = FILTER_UNSURE;
            a.reason = REASON_BUSY;
            filter.asked++;
            filter.unsure_busy++;
            if (send(filter.clients[client].fd, &a, sizeof a, MSG_NOSIGNAL | MSG_DONTWAIT) < 0) return;     /* the server gives up by itself */
            continue;
        }
        {
            Question *q = &filter.questions[i];
            q->state = QUESTION_WAITING;
            q->kind = packet.kind;
            q->client = client;
            q->since = now;
            q->answer = answer_make(packet.id);
            memcpy(q->text, packet.text, sizeof q->text);
            question_judge(q);
        }
    }
}

/* Returns nonzero if some answer has to wait for room in a socket. */
static int answers_send(void)
{
    uint32 i;
    int waiting = 0;
    for (i = 0; i < FILTER_QUESTIONS; i++)
    {
        Question *q = &filter.questions[i];
        if (q->state != QUESTION_ANSWERED) continue;
        if (send(filter.clients[q->client].fd, &q->answer, sizeof q->answer, MSG_NOSIGNAL | MSG_DONTWAIT) == (ssize_t)sizeof q->answer) q->state = QUESTION_FREE;
        else if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) waiting = 1;
        else client_drop(q->client);
    }
    return waiting;
}

static int by_size(const void *a, const void *b) { uint32 x = *(const uint32 *)a, y = *(const uint32 *)b; return (x > y) - (x < y); }

static void filter_report(void)
{
    static uint32 sorted[FILTER_SAMPLES];
    uint32 n = filter.took_count < FILTER_SAMPLES ? filter.took_count : FILTER_SAMPLES;
    memcpy(sorted, filter.took_ms, n * sizeof *sorted);
    qsort(sorted, n, sizeof *sorted, by_size);
    count_left();                       /* so that a new day shows */
#define COUNT(x) (unsigned long long)filter.x
    fprintf(stderr, "[filter] asked %llu, passed %llu, refused by the list %llu, by the model %llu, "
            "unsure: too late %llu, Jev down %llu, cap reached %llu, too busy %llu\n"
            "[filter] requests %llu, errors %llu, told to slow down %llu, texts repeated %llu, tokens %llu, today %u of %u, answer in ms: median %u, 95%% %u\n",
            COUNT(asked), COUNT(passed), COUNT(refused_list), COUNT(refused_model),
            COUNT(unsure_late), COUNT(unsure_down), COUNT(unsure_cap), COUNT(unsure_busy),
            COUNT(requests), COUNT(errors), COUNT(limited), COUNT(repeated), COUNT(tokens), filter.asked_today, filter.daily_cap,
            n ? sorted[n / 2u] : 0u, n ? sorted[n * 95u / 100u] : 0u);
#undef COUNT
}

/* ---- the loop ---- */
static void filter_run(void)
{
    int waiting = 0, running = 0;
    while (!quitting)
    {
        struct curl_waitfd fds[FILTER_CLIENTS + 1u];
        uint32 count = 1, i;
        double now = filter_now(), next = now + 1;
        int left;
        CURLMsg *message;

        fds[0].fd = filter.listener;
        for (i = 0; i < FILTER_CLIENTS; i++) if (filter.clients[i].fd >= 0) fds[count++].fd = filter.clients[i].fd;
        for (i = 0; i < count; i++) { fds[i].events = CURL_WAIT_POLLIN; fds[i].revents = 0; }
        for (i = 0; i <= FILTER_FLIGHTS; i++) if (filter.flights[i].question) next = fmin(next, filter.flights[i].question->since + FILTER_PATIENCE);
        if (now < filter.hold_until) next = fmin(next, filter.hold_until);
        if (now < filter.rest_until) next = fmin(next, filter.rest_until);
        if (waiting) next = fmin(next, now + 0.005);
        if (running < (int)flights_busy() + probe_flying()) next = now;     /* the last perform has finished one: nothing else would wake us for it */
        curl_multi_poll(filter.multi, fds, count, (int)(fmax(0, next - now) * 1000) + 1, NULL);
        if (reporting) { reporting = 0; filter_report(); }

        now = filter_now();
        for (i = 0; i < FILTER_CLIENTS; i++) if (filter.clients[i].fd >= 0) client_read(i, now);
        clients_accept();                                           /* after whoever left has made room */
        curl_multi_perform(filter.multi, &running);
        while ((message = curl_multi_info_read(filter.multi, &left)) != NULL)
        {
            Flight *f = NULL;
            CURLcode result = message->data.result;
            if (message->msg != CURLMSG_DONE) continue;
            curl_easy_getinfo(message->easy_handle, CURLINFO_PRIVATE, (char **)&f);
            if (f->question) flight_done(f, result, filter_now());
        }
        now = filter_now();
        for (i = 0; i <= FILTER_FLIGHTS; i++)
        {
            Question *q = filter.flights[i].question;
            if (!q || now < q->since + FILTER_PATIENCE) continue;
            flight_end(&filter.flights[i]);
            if (q == &filter.probe) { probe_failed(now, "too slow", 0); continue; }
            question_answer(q, FILTER_UNSURE, REASON_LATE, 0);
            text_failed(now);
        }
        if (filter.rests && now >= filter.rest_until) probe_start(now);
        for (i = 0; i < FILTER_QUESTIONS; i++)                      /* no answer can come in time any more */
            if (filter.questions[i].state == QUESTION_WAITING && fmax(now, filter.hold_until) >= filter.questions[i].since + FILTER_PATIENCE)
                question_answer(&filter.questions[i], FILTER_UNSURE, filter.lanes < FILTER_FLIGHTS ? REASON_BUSY : REASON_LATE, 0);
        /* The longest waiting first. */
        while (now >= filter.hold_until && flights_busy() < filter.lanes)
        {
            Question *first = NULL;
            for (i = 0; i < FILTER_QUESTIONS; i++)
                if (filter.questions[i].state == QUESTION_WAITING && (!first || filter.questions[i].since < first->since)) first = &filter.questions[i];
            if (!first) break;
            if (!count_left()) { question_answer(first, FILTER_UNSURE, REASON_CAP, 0); continue; }
            for (i = 0; filter.flights[i].question; i++) {}
            flight_start(&filter.flights[i], first, now);
        }
        curl_multi_perform(filter.multi, &running);
        waiting = answers_send();
    }
}

/* ---- starting ---- */

/* Only for our eyes, and nothing that could become a second header. */
static void key_read(void)
{
    static char header[4200];
    char *key = header + sprintf(header, "Authorization: Bearer ");
    struct stat st;
    ssize_t n;
    int fd = open(filter.key_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW), i;
    if (fd < 0 || fstat(fd, &st)) fail("cannot read the key in %s: %s", filter.key_path, strerror(errno));
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) fail("%s must be a file of ours with mode 0600", filter.key_path);
    n = read(fd, key, 4096);
    close(fd);
    while (n > 0 && (key[n - 1] == '\n' || key[n - 1] == '\r' || key[n - 1] == ' ')) n--;
    if (n <= 0) fail("%s is empty", filter.key_path);
    for (i = 0; i < n; i++) if (key[i] < 33 || key[i] > 126) fail("%s does not look like a key", filter.key_path);
    key[n] = 0;
    filter.headers = curl_slist_append(NULL, header);
    filter.headers = curl_slist_append(filter.headers, "Content-Type: application/json");
    if (!filter.headers) fail("out of memory");
    explicit_bzero(header, sizeof header);
}

static void listen_open(void)
{
    struct sockaddr_un at;
    struct stat st;
    char folder[PATH_MAX];
    int fd;
    memset(&at, 0, sizeof at);
    at.sun_family = AF_UNIX;
    if (strlen(filter.socket_path) >= sizeof at.sun_path) fail("the path of the socket is too long");
    strcpy(at.sun_path, filter.socket_path);
    snprintf(folder, sizeof folder, "%s", filter.socket_path);
    dirname(folder);
    if (stat(folder, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077)) fail("%s must be a folder of ours with mode 0700", folder);
    fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (fd >= 0 && !connect(fd, (struct sockaddr *)&at, sizeof at)) fail("another one is already running on %s", filter.socket_path);
    close(fd);
    unlink(filter.socket_path);
    filter.listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (filter.listener < 0 || bind(filter.listener, (struct sockaddr *)&at, sizeof at) || listen(filter.listener, 8)) fail("cannot listen on %s: %s", filter.socket_path, strerror(errno));
}

static void flights_open(void)
{
    /* The key must not travel in the clear. Only a test on this machine does without TLS. */
    int local = !strncmp(filter.url, "http://127.0.0.1:", 17);
    uint32 i;
    if (!local && strncmp(filter.url, "https://", 8)) fail("--url must be https, or http://127.0.0.1:PORT for tests");
    if (curl_global_init(CURL_GLOBAL_DEFAULT)) fail("no curl");
    multi_open();
    for (i = 0; i <= FILTER_FLIGHTS; i++)
    {
        Flight *f = &filter.flights[i];
        CURL *e = f->easy = curl_easy_init();
        if (!e) fail("no curl");
        curl_easy_setopt(e, CURLOPT_URL, filter.url);
        curl_easy_setopt(e, CURLOPT_PROTOCOLS_STR, local ? "http" : "https");
        curl_easy_setopt(e, CURLOPT_PROXY, "");                     /* whatever the environment says */
        curl_easy_setopt(e, CURLOPT_HTTPHEADER, filter.headers);
        curl_easy_setopt(e, CURLOPT_POST, 1L);
        curl_easy_setopt(e, CURLOPT_WRITEFUNCTION, flight_receive);
        curl_easy_setopt(e, CURLOPT_WRITEDATA, f);
        curl_easy_setopt(e, CURLOPT_PRIVATE, f);
        curl_easy_setopt(e, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(e, CURLOPT_QUICK_EXIT, 1L);                /* never wait for a name server that does not answer */
        curl_easy_setopt(e, CURLOPT_TCP_KEEPALIVE, 1L);
        curl_easy_setopt(e, CURLOPT_HTTP_VERSION, (long)CURL_HTTP_VERSION_1_1);     /* a connection each: one that is stuck takes nothing with it */
    }
    curl_easy_setopt(filter.flights[FILTER_FLIGHTS].easy, CURLOPT_FRESH_CONNECT, 1L);   /* the probe asks about Jev, not about an old connection */
}

static double option_number(const char *name, const char *text, double low, double high)
{
    char *end = NULL;
    double v = text ? strtod(text, &end) : 0;
    if (!text || end == text || *end || !(v >= low && v <= high)) fail("%s needs a number between %g and %g", name, low, high);
    return v;
}

static void usage(void)
{
    printf("Judges chat and signs for delve-server --talk-filter. See server/README.md.\n\n"
           "  --socket PATH       listen here; the folder must be ours alone (0700)\n"
           "  --key PATH          file with the TypeSafe API key, mode 0600\n"
           "  --count PATH        remembers today's number of requests\n"
           "  --words PATH        the word list (talk-words.txt next to this program)\n"
           "  --line-limit P      refuse a line when a bad answer is at least this likely (0.4);\n"
           "                      threats and self-harm 0.1 later, because fights sound like them\n"
           "  --sign-limit P      the same for signs, which stay, and for all questions alike (0.3)\n"
           "  --daily-cap N       requests per day, UTC (100000)\n"
           "  --url URL           for tests: another service, https or http://127.0.0.1:PORT\n\n"
           "SIGUSR1 prints what happened so far, in numbers.\n");
}

int main(int argc, char **argv)
{
    static char words_path[PATH_MAX];
    struct sigaction action;
    FILE *file;
    uint32 i;
    int a;
    filter.url = FILTER_URL;
    filter.limit[0] = 400u;                                         /* chosen with tests/filter_accuracy.py */
    filter.limit[1] = 300u;
    filter.daily_cap = FILTER_DAY_MAX;
    filter.lanes = FILTER_FLIGHTS;
    for (a = 1; a < argc; a++)
    {
        const char *name = argv[a], *value = a + 1 < argc ? argv[a + 1] : NULL;
        if (!strcmp(name, "--help") || !strcmp(name, "-h")) { usage(); return 0; }
        a++;
        if (!strcmp(name, "--socket")) filter.socket_path = value;
        else if (!strcmp(name, "--key")) filter.key_path = value;
        else if (!strcmp(name, "--count")) filter.count_path = value;
        else if (!strcmp(name, "--words")) filter.words_path = value;
        else if (!strcmp(name, "--url")) filter.url = value;
        else if (!strcmp(name, "--line-limit")) filter.limit[0] = (uint32)(option_number(name, value, 0, 1) * 1000 + 0.5);
        else if (!strcmp(name, "--sign-limit")) filter.limit[1] = (uint32)(option_number(name, value, 0, 1) * 1000 + 0.5);
        else if (!strcmp(name, "--daily-cap")) filter.daily_cap = (uint32)option_number(name, value, 0, 1e9);
        else fail("unknown option %s (try --help)", name);
        if (!value) fail("%s needs a value", name);
    }
    if (!filter.socket_path || !filter.key_path || !filter.count_path) fail("--socket, --key and --count are needed (try --help)");
    prctl(PR_SET_DUMPABLE, 0);                                      /* no core file with the key and texts in it */
    if (!filter.words_path)
    {
        ssize_t n = readlink("/proc/self/exe", words_path, sizeof words_path - 20u);
        if (n <= 0) fail("where am I?");
        words_path[n] = 0;
        strcpy(strrchr(words_path, '/') + 1, "talk-words.txt");
        filter.words_path = words_path;
    }
    file = fopen(filter.words_path, "r");
    if (!file || !words_read(&filter.words, file, filter.words_path)) fail("no words in %s", filter.words_path);
    fclose(file);
    if (getrandom(filter.hash_key, sizeof filter.hash_key, 0) != (ssize_t)sizeof filter.hash_key) fail("no randomness");
    for (i = 0; i < FILTER_CLIENTS; i++) filter.clients[i].fd = -1;
    asks_write();
    key_read();
    flights_open();
    count_open();
    memset(&action, 0, sizeof action);
    action.sa_handler = on_signal;
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGUSR1, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    listen_open();
    fprintf(stderr, "[filter] ready: %u words, a line is refused from %.2f and a sign from %.2f, %u of %u requests used today\n",
            filter.words.count, filter.limit[0] / 1000.0, filter.limit[1] / 1000.0, filter.asked_today, filter.daily_cap);
    filter_run();
    unlink(filter.socket_path);
    filter_report();
    return 0;
}

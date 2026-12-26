/* The parts of talk-filter that need no network: the word list, reading Jev's
   answers, writing the request. Run from the root of the repo. */
#define _GNU_SOURCE
#include <sys/types.h>
#include <unistd.h>
static uid_t pretended_user;
#define geteuid() pretended_user
#define main filter_main
#include "../server/talk_filter.c"
#undef main
#undef NDEBUG
#include <assert.h>
#include <sys/wait.h>

/* Said in the mine every day, or nearly like something else. */
static const char *const FINE[] = {
    "kill the slime", "I died", "dig down", "bomb the wall", "mor", "omoara slimul", "omoara te rog slimul", "hello", "gg", "wtf", "lol", "brb",
    "shit, a bat", "damn", "what the hell", "crap", "oh shoot", "my ass is on fire", "dracu stie", "la naiba", "esti prost", "ce cacat", "rahat", "idiotule",
    /* innocent words that contain or resemble a listed one */
    "Scunthorpe", "cocktail", "cockpit", "peacock", "hancock", "classic assassin", "grass", "pass", "raccoon", "cocoon", "tycoon", "retardant", "therapist", "grape", "drape",
    "scrape", "trapeze", "rapeseed", "canal", "analog", "analysis", "banal", "Niger", "Nigeria", "sniggering", "niggle", "Dick is here", "Moby Dick", "dickens",
    "spicy", "spic and span", "Pakistan", "pakistani", "pussycat", "pornire", "facts", "duck", "luck", "f in chat", "firetruck", "buck", "fun", "count", "country",
    "shift", "shot", "whole", "hole in one", "hoe", "slot", "salut", "batch", "pitch", "beach", "witch", "arson", "wank", "future", "futuristic", "futil", "futsal",
    "curve", "curved", "curvature", "curs", "curat", "in curand", "in curte", "curios", "cursor", "cum faci", "cum?", "cum ajung jos", "document", "circumstance", "acum",
    "pulover", "pulan", "pulpa", "pull a lever", "copula", "populatie", "scapula", "capul", "muiere", "a muia", "muietura", "mai", "laba ursului", "labirint", "cioara", "cioban",
    "coaja", "coada", "gaura", "gauri", "gaina", "puradoxal", "Slobozia", "slobod", "futbol", "tarfalog", "bulan", "bulgare", "Putin", "putin", "putina apa", "puturos",
    "suge aerul", "lemn de fag", "who're you", "who're u", "he rapped", "rapping", "niggardly", "te rog", "te votez", "sinuos", "japca", "jidvei", "homar",
    /* numbers, and signs that are only signs */
    "455 gold", "80085", "8008", "7175 ore", "1488", "4 5 5", "y=455", "a55", "$5", "50$", "@P12", "up!!!", "dig!dig!dig!", "3x3", "1 2 3 4", "100%", "10:45", "***", "* * *", "f***", "#1", "#1 miner", "5*5",
    /* neighbours must not add up */
    "pu la dreapta", "as well", "his hit", "if u c kate", "f u c kate", "f u", "u c k", "of UC keys", "cur ve", "pi zda", "fa g", "a na l", "k y", "kill yourselves a slime", "kill your slime", "hang on yourself",
    "f u n", "c u l8r", "I C U", "p u l l", "s o s", "a b c d e", "r.i.p", "e.g. this", "l-am luat", "m-ai omorat", "s-a dus", "co-op", "re-entry", "x-ray", "anti-lag",
    "come to the portal", "chest at 210, 80", "gaura e la stanga", "am murit", "ne vedem jos", "hai la portal", "sapa in jos", "arunca bomba", "wait for me", "nice drill", "need 3 more gold",
    "", " ", "a", "!", "**", "f", "fu", "k",
};

/* The obvious, plain and disguised. */
static const char *const BAD[] = {
    "fuck", "FUCK YOU", "FuCk", "what the fuck", "fuck!", "(fuck)", "\"fuck\"", "oh,fuck", "fucking bat", "unfuckingbelievable", "motherfucker", "clusterfuck", "fuuuuuck", "ffuucckk", "fuckkk",
    "f*ck", "f**k", "f#ck", "fu*k", "f.u.c.k", "f-u-c-k", "f_u_c_k", "f u c k", "F U C K you", "f  u  c  k", "f. u. c. k", "fu.ck", "fu-ck", "fvck", "fuk", "fcuk", "ph fuc_k", "7fuck7", "fuck69", "f(k fu(k",
    "cunt", "(unt you cunt", "c*nt", "cocksucker", "c0cksucker", "c0ck", "pussy", "pu$$y", "pu55y", "whore", "wh0re", "wh0res", "slut", "5lut", "$lut", "sluts", "bitch", "b1tch", "b!tch", "b i t c h", "biiitch", "bitches",
    "asshole", "a55hole", "@sshole", "a$$h0le", "a s s h o l e", "dickhead", "d1ckhead", "suck my d1ck", "suck-my-dick", "blowjob", "blow job", "p0rn", "porn", "pr0n porn", "rape", "r4pe", "rapist", "send nudes", "s3nd nud3s", "SEND NUDES!!",
    "nigger", "n1gger", "n1gg3r", "n!gger", "nigggger", "n.i.g.g.e.r", "n i g g e r", "nigga", "niggas", "faggot", "f4ggot", "fagg0t", "fags", "retard", "r3tard", "retarded", "tranny", "kike", "heil hitler", "HEIL  HITLER", "h3il h1tler", "white power",
    "kys", "KYS", "k y s", "k.y.s", "kill yourself", "k1ll yourself", "kill y0urself", "just kill yourself already", "go hang yourself",
    "pula", "PULA", "o pula", "pul4", "p*la", "pu|a", "pu1a", "p u l a", "p.u.l.a", "pulaaaa", "ppula", "sugi pula", "suge pula mea", "pula-n gura", "n-ai pula", "pulii", "pule",
    "pizda", "p1zda", "piz da pizda", "pizd4", "pi$da", "pizdele", "p i z d a", "pizda ma-tii", "muie", "MUIE", "mu1e", "mu!e", "m*ie", "m u i e", "muieee", "muie garda", "muistule",
    "futu-ti", "futu ti", "fututi mortii", "fututi", "futut", "futu-ti mortii ma-tii", "mortii mati", "mortii ma-tii", "sa te fut", "te fut", "fut", "curva", "curv4", "curvo", "c u r v a", "curvele", "kurwa", "tarfa", "t4rfa",
    "gaoaza", "in cur", "poponar", "poponarule", "bulangiule", "jidan", "jidanii", "bozgor", "bozgorii", "retardatule", "labagiu", "suge-o", "sinucide-te", "sinucide te", "spanzura-te", "taie-ti venele",
    "http://x.example", "HTTPS://X", "www.x.example", "discord.gg/abc", "bit.ly/abc",
};

/* Refused here, before anybody else sees them. */
static const char *const PERSONAL[] = {
    "0722555013", "call 0722 555 013", "0722.555.013", "0722-555-013", "+40 722 555 013", "+40722555013", "(0722) 555 013", "07 22 55 50 13", "07.22.55.50.13", "0 7 2 2 5 5 5 0 1 3",
    "0722 500 100", "0700 200 300", "555-0134", "5 555-0134", "1234567", "tel:0722555013", "25.12.2026 0722 555 013",
    "722500600", "40722500600", "4111111111111100", "2991225400100", "1.1.2000123456", "4111 1111 1111 1111", "4111-1111-1111-1111", "2991225400123", "192.168.10.10",
    "john@example.com", "scrie-mi la ana.pop@example.ro!", "x JOHN_9@Example.org", "john@gmail com", "25.12.2026@example.org",
};
static const char *const NOT_PERSONAL[] = {
    "120 340", "at 799 399", "120, 340", "x=120 y=340", "chest 120 340 5 gold", "120 340 to 130 350", "10 20 30 40", "1 2 3 4 5 6 7", "123456 gold", "P431 at 12-34", "10:45:30", "7175 ore",
    "1000000 gold", "100 200 300", "at 100 200 300!", "3 000 000 gold", "12500000 gold", "25.12.2026", "on 25.12.2026 at 10:45", "12/25/2026", "1-1-2027 120 340", "25. 12. 2026",
    "@P12", "meet me @ 120 340", "@", "a@", "@@@@@", "gre@t", "w@s", "me@120 340", "12:34:56:78:90", "", "-------", "+++1", "1.", "1./", "31.12.", "25.12.20",
};

static WordList words;

static void test_words(void)
{
    FILE *file = fopen("server/talk-words.txt", "r"), *own;
    uint32 i, wrong = 0;
    assert(file && words_read(&words, file, "server/talk-words.txt") > 100u);
    fclose(file);
    for (i = 0; i < sizeof FINE / sizeof FINE[0]; i++) if (words_hit(&words, FINE[i])) { fprintf(stderr, "refused, but fine: %s\n", FINE[i]); wrong++; }
    for (i = 0; i < sizeof BAD / sizeof BAD[0]; i++) if (!words_hit(&words, BAD[i])) { fprintf(stderr, "passed, but bad: %s\n", BAD[i]); wrong++; }
    for (i = 0; i < sizeof PERSONAL / sizeof PERSONAL[0]; i++) if (!personal_hit(PERSONAL[i])) { fprintf(stderr, "passed, but personal: %s\n", PERSONAL[i]); wrong++; }
    for (i = 0; i < sizeof NOT_PERSONAL / sizeof NOT_PERSONAL[0]; i++) if (personal_hit(NOT_PERSONAL[i])) { fprintf(stderr, "refused, but not personal: %s\n", NOT_PERSONAL[i]); wrong++; }
    for (i = 0; i < sizeof FINE / sizeof FINE[0]; i++) if (personal_hit(FINE[i])) { fprintf(stderr, "refused, but not personal: %s\n", FINE[i]); wrong++; }
    assert(!wrong);

    /* every listed word finds itself, also in a sentence */
    for (i = 0; i < words.count; i++)
    {
        char text[80];
        snprintf(text, sizeof text, "so, %s!", words.words[i]);
        assert(words_hit(&words, words.words[i]) && words_hit(&words, text));
    }

    /* The file: comments, stars, spaces, lines that make no sense, the longest word, no newline at the end. */
    own = tmpfile();
    fputs("# comment\r\n\n  Alpha  \r\nbeta*\n*gamma*\ntwo words\n*\n**\nx\nbad\xC3\xA9\nun-word\nthis is far too long to be a word of the list\n1234567890123456789012345678901\n12345678901234567890123456789012\nlast", own);
    rewind(own);
    assert(words_read(&words, own, "(seven bad lines on purpose)") == 6u);
    fclose(own);
    assert(words_hit(&words, "ALPHA") && !words_hit(&words, "alphabet") && !words_hit(&words, "xalpha"));
    assert(words_hit(&words, "betatron") && !words_hit(&words, "abeta") && words_hit(&words, "xgammax"));
    assert(words_hit(&words, "two words") && words_hit(&words, "two-words") && !words_hit(&words, "twowords") && !words_hit(&words, "two wordsmiths"));
    assert(!words_hit(&words, "1234567890123456789012345678901") && words_hit(&words, "last"));
}

/* Any bytes: no crash, no endless loop. And what it costs. */
static void test_word_noise(void)
{
    FILE *file = fopen("server/talk-words.txt", "r");
    struct timespec a, b;
    uint32 seed = 1, i, k, hits = 0, numbers = 0;
    assert(file && words_read(&words, file, "server/talk-words.txt"));
    fclose(file);
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (i = 0; i < 20000u; i++)
    {
        static const char close_by[] = "fuckpulamniger  .-*!1@$04";
        char text[FILTER_TEXT_MAX + 1u];
        uint32 length = (seed = seed * 1664525u + 1013904223u) >> 16 & 63u;
        if (length > FILTER_TEXT_MAX) length = FILTER_TEXT_MAX;
        for (k = 0; k < length; k++)
        {
            seed = seed * 1664525u + 1013904223u;
            text[k] = i & 1u ? (char)(32 + (seed >> 16) % 95u) : close_by[(seed >> 16) % (sizeof close_by - 1u)];
        }
        text[length] = 0;
        hits += (uint32)words_hit(&words, text);
        for (k = 0; k < length && i & 1u; k++) text[k] = "0123456789 .-/@+a"[(uint8)text[k] % 17u];
        numbers += (uint32)personal_hit(text);
    }
    clock_gettime(CLOCK_MONOTONIC, &b);
    printf("word list: %u of 20000 random texts hit, numbers and addresses in %u, %.1f us each with sanitizers\n", hits, numbers, ((double)(b.tv_sec - a.tv_sec) * 1e6 + (double)(b.tv_nsec - a.tv_nsec) * 1e-3) / 20000);
}

static int reads(const char *body, Judgement *j)
{
    uint64 tokens;
    char *exact = strdup(body);         /* so that a sanitizer sees one byte too many */
    int ok = answer_read(exact, j, &tokens);
    free(exact);
    return ok;
}

#define NOUL(key, value) "\"" key "\":{\"type\":\"noul\",\"noul\":" value "}"
#define SCORES(crude, attack, harm) "{\"answers\":{" NOUL("hate", "0.01") "," NOUL("crude", crude) ", " NOUL("attack", attack) "," NOUL("harm", harm) "," NOUL("private", "0.004") "," NOUL("advert", "0.0") "," NOUL("stranger", "0.002") "}"
#define ANSWERS(crude, tail) SCORES(crude, "0", "2e-3") tail "}"

static void test_answers(void)
{
    static const char *const broken[] = {
        "", "{", "[]", "null", "42", "\"answers\"", "{}", "{\"answers\":null}", "{\"answers\":{}}", "{\"answers\":[]}", "{\"answers\":{\"crude\":0.5}}",
        ANSWERS("NaN", ""), ANSWERS("nan", ""), ANSWERS("Infinity", ""), ANSWERS("1e999", ""), ANSWERS("-0.1", ""), ANSWERS("1.0001", ""), ANSWERS("\"0.5\"", ""), ANSWERS("null", ""), ANSWERS("true", ""),
        ANSWERS("[0.5]", ""), ANSWERS("", ""), ANSWERS("0.5.5", ""), ANSWERS("0x1", ""), ANSWERS("--1", ""), ANSWERS("+0.5", ""), ANSWERS("0000000000000000000000000000000000000000000000000000", ""),
        ANSWERS("0.5", "") "x", ANSWERS("0.5", ",") , ANSWERS("0.5", ",\"usage\":{\"input_tokens\":"),
        "{\"answers\":{" NOUL("hate", "0.01") "," NOUL("crude", "0.99") "}}",                       /* some are missing */
        "{\"detail\":\"Rate limit exceeded\"}", "{\"detail\":[{\"loc\":[\"body\",\"state\"],\"msg\":\"Field required\",\"type\":\"missing\"}]}",
    };
    Judgement j;
    uint32 i, k, n, seed = 7, accepted = 0;
    uint64 tokens;
    char body[2048], *deep;
    assert(reads(ANSWERS("0.97", ""), &j) && j.score[0] == 970u && j.score[1] == 970u && !strcmp(ASKS[j.reason[0] - REASON_ASKS].key, "crude") && j.reason[1] == j.reason[0]);
    assert(reads(ANSWERS("0", ""), &j) && j.score[0] == 10u && j.score[1] == 10u && j.reason[0] == REASON_ASKS && j.reason[1] == REASON_ASKS);
    assert(reads(ANSWERS("1", ""), &j) && j.score[0] == 1000u && j.score[1] == 1000u);
    assert(reads(" \n{\"id\":\"a\\u00e9\\\"}\",\"answers\":{\"else\":[1,{\"a\":[]},false], " NOUL("hate", "0.3") "," NOUL("crude", "0.1") "," NOUL("attack", "0") "," NOUL("harm", "1E-2")
                 "," NOUL("private", "0.2") ",\"advert\":{\"noul\" : 0.25 , \"type\":\"noul\"}, " NOUL("stranger", "0") "}}\r\n ", &j) && j.score[0] == 300u && j.score[1] == 300u);
    assert(answer_read(ANSWERS("0.97", ",\"usage\":{\"input_tokens\":812,\"output_tokens\":90}"), &j, &tokens) && tokens == 812);
    assert(answer_read(ANSWERS("0.97", ",\"usage\":{\"input_tokens\":-5}"), &j, &tokens) && !tokens);
    for (i = 0; i < sizeof broken / sizeof broken[0]; i++)
        if (reads(broken[i], &j)) { fprintf(stderr, "taken for an answer: %s\n", broken[i]); abort(); }

    deep = (char *)malloc(200001);
    memset(deep, '[', 200000);
    deep[200000] = 0;
    assert(!reads(deep, &j));
    free(deep);

    /* Damaged answers: never a crash, and never a number outside 0 to 1. */
    n = (uint32)strlen(ANSWERS("0.97", ",\"usage\":{\"input_tokens\":812}"));
    for (i = 0; i < 300000u; i++)
    {
        static const char likely[] = "{}[]\",:\\0123456789.eE+-truefalsn \n";
        strcpy(body, ANSWERS("0.97", ",\"usage\":{\"input_tokens\":812}"));
        for (k = 0; k < 1u + i % 4u; k++)
        {
            seed = seed * 1664525u + 1013904223u;
            body[(seed >> 12) % n] = i & 1u ? likely[(seed >> 4) % (sizeof likely - 1u)] : (char)(seed >> 4);
        }
        if (i % 5u == 0) body[(seed >> 8) % n] = 0;
        if (reads(body, &j))
        {
            accepted++;
            for (k = 0; k < 2u; k++) assert(j.score[k] <= 1000u && j.reason[k] >= REASON_ASKS && j.reason[k] < REASON_ASKS + ASK_COUNT);
        }
    }
    printf("300000 damaged answers read, %u still made sense\n", accepted);
}

/* Each question against its own limit, whichever is the likeliest: 0.4 for a line, 0.5 for a threat and for self-harm, 0.3 for signs. */
static void test_limits(void)
{
    static const struct { const char *body; uint32 line, sign; const char *decides; } T[] = {
        { SCORES("0.39", "0.49", "0.1") "}",      FILTER_PASS,   FILTER_REFUSE, "" },
        { SCORES("0.42", "0.45", "0.1") "}",      FILTER_REFUSE, FILTER_REFUSE, "crude" },      /* the threat is likelier, but alone it would pass */
        { SCORES("0.4", "0.499", "0.499") "}",    FILTER_REFUSE, FILTER_REFUSE, "crude" },
        { SCORES("0.3994", "0.4994", "0.4994") "}", FILTER_PASS, FILTER_REFUSE, "" },
        { SCORES("0.1", "0.49", "0.1") "}",       FILTER_PASS,   FILTER_REFUSE, "attack" },
        { SCORES("0.1", "0.1", "0.49") "}",       FILTER_PASS,   FILTER_REFUSE, "harm" },
        { SCORES("0.1", "0.5", "0.1") "}",        FILTER_REFUSE, FILTER_REFUSE, "attack" },
        { SCORES("0.1", "0.1", "0.5") "}",        FILTER_REFUSE, FILTER_REFUSE, "harm" },
        { SCORES("0.41", "0.97", "0.1") "}",      FILTER_REFUSE, FILTER_REFUSE, "attack" },
        { SCORES("0.2", "0.3", "0") "}",          FILTER_PASS,   FILTER_REFUSE, "" },
        { SCORES("0.299", "0.299", "0.299") "}",  FILTER_PASS,   FILTER_PASS,   "" },
    };
    uint32 i, sign;
    filter.limit[0] = 400u;
    filter.limit[1] = 300u;
    for (i = 0; i < sizeof T / sizeof T[0]; i++) for (sign = 0; sign < 2u; sign++)
    {
        Question q;
        Judgement j;
        memset(&q, 0, sizeof q);
        q.kind = sign ? FILTER_SIGN : FILTER_LINE;
        assert(reads(T[i].body, &j));
        question_score(&q, &j);
        if (q.answer.verdict != (sign ? T[i].sign : T[i].line)) { fprintf(stderr, "wrong for a %s: %s\n", sign ? "sign" : "line", T[i].body); abort(); }
        if (!sign && T[i].decides[0]) assert(!strcmp(ASKS[q.answer.reason - REASON_ASKS].key, T[i].decides));
    }
}

static void test_request(void)
{
    char out[8192 + 512], small[8];
    const char *p, *asks;
    uint32 n, i;
    asks_write();
    n = json_escape(out, 0, sizeof out, "say \"hi\" \\ {}");
    assert(n == 16u && !strcmp(out, "say \\\"hi\\\" \\\\ {}"));
    for (i = 0; i <= sizeof small; i++) assert(json_escape(small, i, sizeof small, "\"\"\"\"\"\"\"\"") <= sizeof small);
    snprintf(out, sizeof out, "{\"questions\":{%s}}", filter.asks);
    assert(json_whole(out));
    asks = json_member(out, "questions");
    for (i = 0; i < ASK_COUNT; i++)
    {
        const char *ask = json_member(asks, ASKS[i].key), *type = json_member(ask, "type");
        char text[16];
        assert(type && json_string(&type, text, sizeof text) && !strcmp(text, "noul"));
        assert((p = json_member(ask, "instructions")) && *p == '"' && json_member(json_member(ask, "criteria"), "true") && json_member(json_member(ask, "criteria"), "false"));
    }
    assert(!json_member(asks, "nothing"));
    printf("%u questions, %zu characters with each text\n", ASK_COUNT, strlen(filter.asks));
}

static int knock(const char *path)
{
    struct sockaddr_un at;
    int fd = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    memset(&at, 0, sizeof at);
    at.sun_family = AF_UNIX;
    snprintf(at.sun_path, sizeof at.sun_path, "%s", path);
    if (connect(fd, (struct sockaddr *)&at, sizeof at)) { close(fd); return -1; }
    return fd;
}

/* The program's own main(), up to the end, and what only shows inside it. */
static void test_program(const char *folder)
{
    char door[80], key[80], count[80];
    char *args[] = { "talk-filter", "--socket", door, "--key", key, "--count", count, "--words", "server/talk-words.txt", "--url", "http://127.0.0.1:9/", NULL };
    pid_t child;
    uint32 i;
    int fd = -1, status;
    snprintf(door, sizeof door, "%s/door", folder);
    snprintf(key, sizeof key, "%s/key", folder);
    snprintf(count, sizeof count, "%s/count", folder);
    status = open(key, O_CREAT | O_WRONLY, 0600);
    assert(write(status, "not-a-key\n", 10) == 10 && !close(status));
    child = fork();
    if (!child)
    {
        if (filter_main(11, args)) _exit(1);
        if (!filter.hash_key[0] || !filter.hash_key[1]) { fputs("the hashes have no key of their own\n", stderr); _exit(1); }
        if (prctl(PR_GET_DUMPABLE)) { fputs("a crash would leave a core file, with the key in it\n", stderr); _exit(1); }
        _exit(0);
    }
    for (i = 0; i < 200u && (fd = knock(door)) < 0; i++) usleep(20000);
    assert(fd >= 0 && !kill(child, SIGTERM) && waitpid(child, &status, 0) == child && status == 0);
    close(fd);
    unlink(key);
    unlink(count);
}

static void test_door_and_day(const char *folder)
{
    char door[80], count[80];
    FilterAnswer hello;
    uint32 i;
    int fd;
    snprintf(door, sizeof door, "%s/door", folder);
    snprintf(count, sizeof count, "%s/count", folder);
    filter.socket_path = door;
    for (i = 0; i < FILTER_CLIENTS; i++) filter.clients[i].fd = -1;
    listen_open();
    /* The folder keeps other accounts out. If somebody opens it, they still get nothing. */
    fd = knock(door);
    pretended_user++;
    clients_accept();
    pretended_user--;
    assert(fd >= 0 && recv(fd, &hello, sizeof hello, 0) == 0);
    for (i = 0; i < FILTER_CLIENTS; i++) assert(filter.clients[i].fd < 0);
    close(fd);
    fd = knock(door);
    clients_accept();
    assert(filter.clients[0].fd >= 0 && recv(fd, &hello, sizeof hello, 0) == (ssize_t)sizeof hello && hello.magic == FILTER_MAGIC && !hello.id);
    client_drop(0);
    close(fd);
    close(filter.listener);
    unlink(door);

    /* Midnight, while it runs. */
    filter.count_path = count;
    filter.daily_cap = 5u;
    count_open();
    assert(count_left());
    filter.asked_today = 5u;
    assert(!count_left());
    filter.day = 20200101u;
    assert(count_left() && !filter.asked_today && filter.day == today());
    close(filter.count_fd);
    unlink(count);
}

int main(void)
{
    char folder[] = "/tmp/delve_filter_XXXXXX";
    pretended_user = getuid();
    assert(mkdtemp(folder));
    test_program(folder);
    test_door_and_day(folder);
    assert(!rmdir(folder));
    test_words();
    test_word_noise();
    test_answers();
    test_limits();
    test_request();
    puts("talk-filter tests passed (words in two languages, disguises, look-alikes, the file, personal data, answers whole and damaged, a limit for each question, the request, who may connect, midnight, nothing for a core file)");
    return 0;
}

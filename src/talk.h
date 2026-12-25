/* What players tell each other: lines that show as bubbles over their miners,
   and signs that stay where they were put. The host owns one Talk, everybody
   else has a copy. Included by game.c before multiplayer.h.

   Every change takes the next serial, so "what is new since serial n" is a scan,
   and a gateway can tell each browser just that. Text is printable ASCII, which
   is all the pixel font is sure to have; web/shell.html takes the accents off. */
#define SAY_MAX         60u         /* characters, without the final zero */
#define TALK_LINES      16u
#define TALK_SIGNS      64u         /* per floor; one more replaces the oldest */
#define TALK_OWN_SIGNS  8u          /* the same for one miner */
#define TALK_WAIT       0.8f        /* seconds between two orders of one miner; its own game waits a little longer */
#define TALK_PER_SECOND 20.0f       /* of all miners together: every line goes to everybody */
#define TALK_ORDERS     20u         /* one tick never accepts more than a second's worth */
#define TALK_SENT       4u          /* own texts that may be on their way at once */

enum { TALK_NOTHING, TALK_SAY, TALK_SIGN };

typedef struct {
    uint32 serial;                  /* zero: never used */
    uint16 slot;                    /* who said it */
    char text[SAY_MAX + 2u];
} TalkLine;

typedef struct {
    uint32 serial;                  /* zero: never used */
    uint32 owner;                   /* guest id; only the host cares, and zero after a restart */
    int16 x, y;                     /* its tile */
    char text[SAY_MAX + 4u];        /* empty: taken down */
} TalkSign;

typedef struct {
    uint32 serial;                  /* of the latest change; starts at one, zero is a listener who has heard nothing */
    uint32 said;                    /* lines so far; line n is in lines[n % TALK_LINES] */
    TalkLine lines[TALK_LINES];
    TalkSign signs[TALK_SIGNS];
} Talk;

/* An order the host has accepted. */
typedef struct {
    uint32 guest;                   /* who gave it: slots are used again, ids are not */
    uint16 slot;
    int16 x, y;                     /* a sign's tile, chosen when it was written */
    uint8 kind;                     /* TALK_* */
    char text[SAY_MAX + 1u];
} TalkOrder;

/* A text of our own that has not come back from the host yet. */
typedef struct {
    float left;                     /* seconds until we give up on it; zero: nothing to wait for */
    uint32 after;                   /* the talk's serial when it went out */
    uint8 kind;
    char text[SAY_MAX + 1u];
} TalkSent;

/* Printable, single spaces, none at the ends, at most SAY_MAX. text need not end within size. */
static void talk_clean(char out[SAY_MAX + 1u], const char *text, uint32 size)
{
    uint32 i, n = 0;
    for (i = 0; i < size && text[i] && n < SAY_MAX; i++)
    {
        if (text[i] < 32 || text[i] > 126 || (text[i] == ' ' && (!n || out[n - 1u] == ' '))) continue;
        out[n++] = text[i];
    }
    if (n && out[n - 1u] == ' ') n--;
    out[n] = 0;
}

static int talk_text_valid(const char *text, uint32 size)
{
    uint32 i;
    for (i = 0; i < size && text[i]; i++) if (text[i] < 32 || text[i] > 126) return 0;
    return i <= SAY_MAX && i < size;
}

static int talk_valid(const Talk *t)
{
    uint32 i;
    for (i = 0; i < TALK_LINES; i++)
        if (t->lines[i].slot >= DELVE_PLAYERS || !talk_text_valid(t->lines[i].text, sizeof t->lines[i].text)) return 0;
    for (i = 0; i < TALK_SIGNS; i++)
    {
        const TalkSign *s = &t->signs[i];
        if (s->x < 0 || s->x >= WORLD_WIDTH || s->y < 0 || s->y >= WORLD_HEIGHT || !talk_text_valid(s->text, sizeof s->text)) return 0;
    }
    return 1;
}

static void sign_remove(Talk *t, TalkSign *s)
{
    memset(s->text, 0, sizeof s->text);
    s->serial = ++t->serial;
}

static void signs_clear(Talk *t)
{
    uint32 i;
    for (i = 0; i < TALK_SIGNS; i++) if (t->signs[i].text[0]) sign_remove(t, &t->signs[i]);
}

/* Changes whenever a sign does, and not for a line. */
static uint32 signs_serial(const Talk *t)
{
    uint32 i, latest = 0;
    for (i = 0; i < TALK_SIGNS; i++) if (t->signs[i].serial > latest) latest = t->signs[i].serial;
    return latest;
}

/* ---- signs on disk: a small file next to the run ----
   Not in the run itself: its layout is fixed, and a server refuses a world with
   another one. A file that is damaged or of another floor means no signs. */
#define SIGNS_MAGIC 0x444C5301u
typedef struct {
    uint32 magic, size, seed, floor;
    TalkSign signs[TALK_SIGNS];
    uint64 checksum;                /* of everything before it */
} SignsFile;

static void signs_pack(SignsFile *file, const Talk *t, uint32 seed, uint32 floor)
{
    memset(file, 0, sizeof *file);
    file->magic = SIGNS_MAGIC;
    file->size = (uint32)sizeof *file;
    file->seed = seed;
    file->floor = floor;
    memcpy(file->signs, t->signs, sizeof file->signs);
    file->checksum = snapshot_checksum((const uint8 *)file, offsetof(SignsFile, checksum));
}

static int signs_unpack(Talk *t, const SignsFile *file, uint32 seed, uint32 floor)
{
    Talk loaded = {0};
    uint32 i;
    if (file->magic != SIGNS_MAGIC || file->size != sizeof *file || file->seed != seed || file->floor != floor ||
        file->checksum != snapshot_checksum((const uint8 *)file, offsetof(SignsFile, checksum))) return 0;
    memcpy(loaded.signs, file->signs, sizeof loaded.signs);
    if (!talk_valid(&loaded)) return 0;
    loaded.serial = signs_serial(&loaded) + 1u;
    for (i = 0; i < TALK_SIGNS; i++) loaded.signs[i].owner = 0;     /* ids start over */
    *t = loaded;
    return 1;
}

static int signs_read(Talk *t, const char *path, uint32 seed, uint32 floor)
{
    SignsFile kept;
    FILE *file = fopen(path, "rb");
    int ok;
    if (file == NULL) return 0;
    ok = fread(&kept, sizeof kept, 1, file) == 1;
    fclose(file);
    return ok && signs_unpack(t, &kept, seed, floor);
}

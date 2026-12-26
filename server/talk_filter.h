/* What delve-server (talk_gate.c) and talk-filter (talk_filter.c) share: the
   packets between them, and what both can judge by themselves: the word list and
   obvious personal data. The program looks there first, and the server falls back
   on it while the program is away. */
#include <stdio.h>
#include <string.h>
#include "dependable_c.h"

/* ---- packets ----
   One question or answer per packet on a Unix SOCK_SEQPACKET socket, between two
   programs built together on one machine. The program speaks first: an answer
   with id zero says that it is there. Nobody tells it who wrote the text. */
#define FILTER_MAGIC    0x444C4601u
#define FILTER_TEXT_MAX 60u             /* SAY_MAX */

enum { FILTER_LINE = 1, FILTER_SIGN = 2 };          /* TALK_SAY, TALK_SIGN */
enum { FILTER_WAIT, FILTER_PASS, FILTER_REFUSE, FILTER_UNSURE };    /* unsure: the list has nothing against it, and nobody else could be asked */

typedef struct {
    uint32 magic, id;
    uint8 kind;
    char text[FILTER_TEXT_MAX + 3u];    /* printable ASCII, ends with a zero */
} FilterQuestion;

typedef struct {
    uint32 magic, id;
    uint8 verdict;
    uint8 reason;                       /* for tests/filter_accuracy.py: what decided, see talk_filter.c */
    uint16 score;                       /* how likely the yes to that question is, in thousandths */
} FilterAnswer;

/* ---- the word list ----
   server/talk-words.txt explains its format. A word is matched against a whole
   word of the text, letter by letter, with these disguises:
     - capitals, and digits and signs that look like letters:  FuCk  sh1t  a$$
     - a letter written several times (but never fewer times than in the list)
     - a number is never a word, whatever its digits look like
     - * or # in place of a letter inside a word of four letters or more:  f*ck
     - points, dashes and the like between the letters:  f.u.c.k  fu-ck  (not ': who're)
     - spaces between single letters:  f u c k   (never "fu ck": that way
       innocent neighbours would add up to something) */
#define WORDS_MAX       1024u
#define WORD_LETTERS    31u             /* one bit each in a mask */

typedef struct {
    uint32 count;
    char words[WORDS_MAX][WORD_LETTERS + 1u];
    uint8 lengths[WORDS_MAX], open_start[WORDS_MAX], open_end[WORDS_MAX];
} WordList;

static int word_is_letter(char c) { return c >= 'a' && c <= 'z'; }
static int word_is_digit(char c) { return c >= '0' && c <= '9'; }
static char word_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c; }

/* Could c, already in lower case, stand for this letter of a word? */
static int word_letter_fits(char c, char letter)
{
    if (c == letter) return 1;
    switch (c)
    {
        case '0': return letter == 'o';
        case '1': case '!': case '|': return letter == 'i' || letter == 'l';
        case '3': return letter == 'e';
        case '4': case '@': return letter == 'a';
        case '5': case '$': return letter == 's';
        case '7': case '+': return letter == 't';
        case '8': return letter == 'b';
        case '9': return letter == 'g';
        case '(': return letter == 'c';
    }
    return 0;
}

/* Is it there from this place on, perhaps inside a longer word? states has a bit for each letter of the word
   that the text up to here may have reached. */
static int word_found_at(const char *text, int inside, const char *word, uint32 length, int open_end)
{
    uint32 states = 1u, last = 1u << (length - 1u), i, k;
    int apart = !inside, spaced = 0;    /* only single letters so far, with something in between; with spaces */
    int plain = word_is_letter(word_lower(text[0]));    /* not only digits and signs */
    if (!word_letter_fits(word_lower(text[0]), word[0])) return 0;
    for (i = 1; states; i++)
    {
        char c = word_lower(text[i]), before = word_lower(text[i - 1u]);
        uint32 fits = 0, next;
        if ((states & last) && plain && before != '*' && before != '#' && ((open_end && !spaced) || !word_is_letter(c))) return 1;
        if (!c) return 0;
        plain |= word_is_letter(c);
        if (word_is_letter(c) || word_is_digit(c))
        {
            if ((word_is_letter(before) || word_is_digit(before)) && c != before) apart = 0;
            for (k = 0; k < length; k++) if (word_letter_fits(c, word[k])) fits |= 1u << k;
            states = (states << 1 | states) & fits;
            continue;
        }
        /* A sign may be a letter, a gap inside the word, or the gap between two words of the list. */
        for (k = 0; k < length; k++) if (word_letter_fits(c, word[k]) || word[k] == ' ' || (length >= 4u && (c == '*' || c == '#') && word[k] != ' ')) fits |= 1u << k;
        next = (states << 1 | states) & fits;
        if (c == ' ' ? apart : c != '\'') next |= states;
        spaced |= c == ' ';
        states = next;
    }
    return 0;
}

/* text ends with a zero. Returns nonzero if a word of the list is in it. */
static int words_hit(const WordList *list, const char *text)
{
    uint32 i, w;
    for (i = 0; text[i]; i++)
    {
        int inside = i && word_is_letter(word_lower(text[i - 1u]));
        for (w = 0; w < list->count; w++)
            if ((!inside || list->open_start[w]) && word_found_at(text + i, inside, list->words[w], list->lengths[w], list->open_end[w])) return 1;
    }
    return 0;
}

/* ---- obvious personal data ----
   A phone, card or identity number and an e-mail address are refused before
   anybody else sees them. Seven digits are such a number, whatever signs stand
   between them. With spaces it takes nine: miners name places, "120 340 5 gold".
   Dates may pass, and numbers that are all round and not too long: "100 200 300", "1000000".
   Names, streets, schools and numbers in words nobody can recognise like this. */
static int personal_mail_char(char c) { return word_is_letter(word_lower(c)) || word_is_digit(c) || c == '.' || c == '-' || c == '_' || c == '+'; }

/* The length of a date like 25.12.2026 or 12/25/2026, or zero. */
static uint32 personal_date(const char *text)
{
    unsigned a = 0, b = 0, year = 0;
    int size = 0;
    if (sscanf(text, "%2u%*1[./-]%2u%*1[./-]%4u%n", &a, &b, &year, &size) != 3) return 0;
    return a - 1u < 31u && b - 1u < 31u && year - 1900u < 200u && !word_is_digit(text[size]) ? (uint32)size : 0u;
}

static int personal_hit(const char *text)
{
    uint32 i = 0, digits = 0, tight = 0, before = 0, size;      /* tight: since the last space */
    int odd = 0;                                                /* not every number is round */
    while (text[i])
    {
        const char c = text[i];
        if (word_is_digit(c))
        {
            size = personal_date(text + i);
            if (!size)
            {
                while (word_is_digit(text[i + size])) size++;
                digits += size;
                tight += size;
                odd |= c == '0' || size < 3u || size > 8u || text[i + size - 1u] != '0' || text[i + size - 2u] != '0';
                if (odd && (tight >= 7u || digits >= 9u)) return 1;
            }
            before += size;
            i += size;
            continue;
        }
        if (c == ' ') tight = 0;
        else if (!strchr(".-/()+", c)) { digits = tight = 0; odd = 0; }
        if (c == '@' && before >= 2u && word_is_letter(word_lower(text[i + 1u])))
        {
            for (size = 1; personal_mail_char(text[i + size]); size++) {}
            if (size > 4u) return 1;
        }
        before = personal_mail_char(c) ? before + 1u : 0u;
        i++;
    }
    return 0;
}

/* Takes the words of an open file. Reports lines it cannot use by their number,
   and goes on. Returns how many words there are now. */
static uint32 words_read(WordList *list, FILE *file, const char *path)
{
    char line[256];
    uint32 number = 0;
    list->count = 0;
    while (fgets(line, sizeof line, file))
    {
        uint32 from = 0, to = (uint32)strlen(line), i, n = 0;
        char *word;
        int first, last, good = 1;
        number++;
        while (to && (line[to - 1u] == '\n' || line[to - 1u] == '\r' || line[to - 1u] == ' ' || line[to - 1u] == '\t')) to--;
        while (from < to && (line[from] == ' ' || line[from] == '\t')) from++;
        if (from == to || line[from] == '#') continue;
        first = line[from] == '*';
        last = to - from > 1u && line[to - 1u] == '*';
        from += (uint32)first;
        to -= (uint32)last;
        if (list->count == WORDS_MAX) { fprintf(stderr, "%s:%u: more than %u words\n", path, number, WORDS_MAX); break; }
        word = list->words[list->count];
        for (i = from; i < to && good; i++)
        {
            char c = word_lower(line[i]);
            good = n < WORD_LETTERS && (word_is_letter(c) || word_is_digit(c) || (c == ' ' && n && word[n - 1u] != ' '));
            if (good) word[n++] = c;
        }
        if (!good || n < 2u) { fprintf(stderr, "%s:%u: not a word of 2 to %u plain letters\n", path, number, WORD_LETTERS); continue; }
        word[n] = 0;
        list->lengths[list->count] = (uint8)n;
        list->open_start[list->count] = (uint8)first;
        list->open_end[list->count] = (uint8)last;
        list->count++;
    }
    return list->count;
}

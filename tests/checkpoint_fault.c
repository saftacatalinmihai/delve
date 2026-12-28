#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dirent.h>
#include "../server/room.c"

static char world[512], stage[520], backup[520];
static int fail_promotion, failed_promotion;
int __real_rename(const char *, const char *);
int __wrap_rename(const char *from, const char *to)
{
    if (fail_promotion && strcmp(from, stage) == 0 && strcmp(to, world) == 0)
    {
        failed_promotion++;
        errno = EIO;
        return -1;
    }
    return __real_rename(from, to);
}
static size_t read_fixture(const char *path, uint8 *bytes)
{
    FILE *f = fopen(path, "rb");
    size_t n;
    assert(f);
    n = fread(bytes, 1, SAVE_BUFFER_BYTES, f);
    assert(n && !ferror(f));
    assert(fclose(f) == 0);
    return n;
}
int main(void)
{
    char dir[] = "/tmp/delve-rename-fault-XXXXXX";
    static uint64 original[SAVE_BUFFER_BYTES/8u], latest[SAVE_BUFFER_BYTES/8u], after[SAVE_BUFFER_BYTES/8u];
    uint64 size;
    GameState *scratch = calloc(1, sizeof(*scratch));
    char reason[256];
    size_t prior_size, latest_size, after_size;
    uint32 gold;
    assert(scratch && mkdtemp(dir));
    snprintf(world, sizeof world, "%s/world.marshal", dir);
    snprintf(stage, sizeof stage, "%s.tmp", world);
    snprintf(backup, sizeof backup, "%s.prev", world);
    assert(room_set_save_path(world) && room_set_save_interval(3600) && room_start(NULL, 0, 1));
    gold = room.run->gold;
    prior_size = read_fixture(world, (uint8 *)original);
    room.run->gold = gold + 100u;
    assert(room_save_now());
    room_stop();
    latest_size = read_fixture(world, (uint8 *)latest);
    after_size = read_fixture(backup, (uint8 *)after);
    assert(prior_size == after_size && !memcmp(original, after, prior_size));
    assert(room_save_inspect(world, scratch, after, &size, reason, sizeof reason) == ROOM_LOAD_OK);
    assert(scratch->run->gold == gold + 100u);
    assert(room_save_inspect(backup, scratch, after, &size, reason, sizeof reason) == ROOM_LOAD_OK);
    assert(scratch->run->gold == gold);
    puts("normal rotation preserved readable prior snapshot");
    {
        FILE *f = fopen(world, "r+b");
        int c;
        assert(f && fseek(f, 300000L, SEEK_SET) == 0);
        c = fgetc(f);
        assert(c != EOF && fseek(f, -1, SEEK_CUR) == 0 && fputc(c ^ 0x55, f) != EOF && fclose(f) == 0);
    }
    assert(room_save_inspect(world, scratch, after, &size, reason, sizeof reason) == ROOM_LOAD_CORRUPT);
    fail_promotion = 1;
    assert(!room_save_commit(world, (uint8 *)latest, latest_size, 1));
    fail_promotion = 0;
    assert(failed_promotion == 1);
    after_size = read_fixture(backup, (uint8 *)after);
    if (after_size != prior_size || memcmp(after, original, prior_size))
    {
        fprintf(stderr, "FAIL: final rename failure replaced known-good .prev; reader result=%d\n", room_save_inspect(backup, scratch, after, &size, reason, sizeof reason));
        return 1;
    }
    assert(room_save_inspect(backup, scratch, after, &size, reason, sizeof reason) == ROOM_LOAD_OK);
    assert(room_start(NULL, 0, 1));
    assert(stats.recovered_from_prev == 1 && room.run->gold == gold);
    room_stop();
    printf("PASS: fallback byte-for-byte unchanged and real room recovered gold=%u\n", gold);
    free(scratch);
    {
        DIR *d = opendir(dir);
        struct dirent *entry;
        char file[1024];
        assert(d);
        while ((entry = readdir(d)) != NULL)
        {
            if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
            assert(snprintf(file, sizeof file, "%s/%s", dir, entry->d_name) < (int)sizeof file);
            assert(unlink(file) == 0);
        }
        assert(closedir(d) == 0 && rmdir(dir) == 0);
    }
    return 0;
}

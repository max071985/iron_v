/* Regression tests: storage */
#include "regress.h"
#include <string.h>
#include "nvs.h"
#include "ota.h"
#include "light.h"
#include "shell.h"
#include "console.h"

#define SECTORS         NVS_SECTOR_COUNT
#define HDR_BYTES       20U

static uint8_t s_image[SECTORS][NVS_FLASH_SECTOR_SIZE];

static void image_save(void)
{
    for (uint32_t i = 0U; i < SECTORS; i++)
    {
        memcpy(s_image[i], nvs_mock_sector(i), NVS_FLASH_SECTOR_SIZE);
    }
}

static void image_load(void)
{
    for (uint32_t i = 0U; i < SECTORS; i++)
    {
        memcpy(nvs_mock_sector(i), s_image[i], NVS_FLASH_SECTOR_SIZE);
    }
    nvs_mock_reboot();
}

static bool image_unchanged(uint32_t i)
{
    return memcmp(s_image[i], nvs_mock_sector(i), NVS_FLASH_SECTOR_SIZE) == 0;
}

static uint32_t crc32_ref(const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0U; i < len; i++)
    {
        crc ^= p[i];
        for (uint32_t b = 0U; b < 8U; b++)
        {
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xEDB88320U : 0U);
        }
    }
    return ~crc;
}

/* One entry of the format older firmware wrote */
static void old_entry(uint32_t index, const char *key, nvs_type_t type, const void *val, uint16_t len)
{
    nvs_entry_t ent;
    memset(&ent, 0, sizeof(ent));
    ent.magic = NVS_MAGIC;
    strncpy((char *)ent.key, key, NVS_KEY_MAX_LEN - 1U);
    ent.val_len = len;
    ent.type = (uint8_t)type;
    ent.flags = NVS_FLAG_VALID;
    memcpy(ent.val, val, len);
    ent.crc32 = crc32_ref(&ent, offsetof(nvs_entry_t, crc32));
    memcpy(nvs_mock_sector(0U) + HDR_BYTES + index * sizeof(ent), &ent, sizeof(ent));
}

/* Main loop passes with nothing pending: enough to erase every older copy */
static void settle(void)
{
    for (uint32_t i = 0U; i < 2U * SECTORS; i++)
    {
        nvs_tick(1000000000ULL + i);
    }
}

/* A board in the field: the single sector as older firmware left it */
static void old_board(uint32_t seq)
{
    nvs_mock_reset();
    uint32_t light = 7U;
    uint32_t boots = 5U;
    old_entry(0U, "light", NVS_TYPE_U32, &light, 4U);
    old_entry(1U, "wifi_ssid", NVS_TYPE_STR, "HomeNet", 8U);
    old_entry(2U, "wifi_pass", NVS_TYPE_STR, "goodpass1", 10U);
    old_entry(3U, "boot_count", NVS_TYPE_U32, &boots, 4U);
    uint32_t hdr[5] = { NVS_SECTOR_MAGIC, seq, 4U, 0U, 0U };
    hdr[4] = crc32_ref(hdr, 16U);
    memcpy(nvs_mock_sector(0U), hdr, sizeof(hdr));
    nvs_mock_reboot();
}

static bool str_is(const char *key, const char *want)
{
    char buf[NVS_VAL_MAX_LEN];
    return nvs_get_str(key, buf, sizeof(buf)) == NVS_OK && strcmp(buf, want) == 0;
}

static uint32_t u32_of(const char *key)
{
    uint32_t v = 0xDEADU;
    (void)nvs_get_u32(key, &v);
    return v;
}

static bool gate_busy(void)
{
    return true;
}

static uint32_t erases(void)
{
    nvs_stats_t st;
    (void)nvs_get_stats(&st);
    return st.erases_count;
}

static bool is_old_state(void)
{
    uint32_t v;
    return u32_of("light") == 7U && str_is("wifi_ssid", "HomeNet") && str_is("wifi_pass", "goodpass1") &&
           nvs_get_u32("added", &v) == NVS_ERR_NOT_FOUND;
}

static bool is_new_state(void)
{
    return u32_of("light") == 8U && str_is("wifi_ssid", "NewNet") && str_is("wifi_pass", "newpass22") &&
           u32_of("added") == 3U;
}

static void change_all(void)
{
    (void)nvs_set_u32("light", 8U);
    (void)nvs_set_str("wifi_ssid", "NewNet");
    (void)nvs_set_str("wifi_pass", "newpass22");
    (void)nvs_set_u32("added", 3U);
}

/* Cuts the power after every possible number of flash steps of one commit */
static void power_cut_sweep(const char *what)
{
    image_save();
    bool done = false;
    bool torn = false;
    for (uint32_t budget = 0U; budget < NVS_FLASH_SECTOR_SIZE && !done; budget++)
    {
        image_load();
        change_all();
        nvs_mock_power_cut(budget);
        done = (nvs_commit() == NVS_OK);
        nvs_mock_reboot();
        torn = torn || !(done ? is_new_state() : (is_old_state() || is_new_state()));
    }
    REGRESS_ASSERT(done && !torn, what);
}

static bool flash_contains(const char *text)
{
    size_t len = strlen(text);
    for (uint32_t s = 0U; s < SECTORS; s++)
    {
        for (size_t i = 0U; i + len <= NVS_FLASH_SECTOR_SIZE; i++)
        {
            if (memcmp(nvs_mock_sector(s) + i, text, len) == 0)
            {
                return true;
            }
        }
    }
    return false;
}

static void regress_nvs_upgrade_and_boot(void)
{
    old_board(9U);
    image_save();
    REGRESS_ASSERT(is_old_state(), "settings written by older firmware load in full");
    REGRESS_ASSERT(u32_of("boot_count") == 6U, "boot counted in RAM");
    nvs_tick(1000000U);
    nvs_tick(100000000U);
    REGRESS_ASSERT(!nvs_commit_pending() && erases() == 0U && image_unchanged(0U) && image_unchanged(1U),
                   "a boot without changes writes nothing");
    nvs_mock_reboot();
    REGRESS_ASSERT(u32_of("boot_count") == 6U, "unsaved boots are not accumulated");

    (void)nvs_set_u32("light", 8U);
    REGRESS_ASSERT(nvs_commit() == NVS_OK && erases() == 1U, "a change costs one erase");
    REGRESS_ASSERT(image_unchanged(0U), "the live copy is not touched by the next commit");
    nvs_mock_reboot();
    REGRESS_ASSERT(u32_of("light") == 8U && u32_of("boot_count") == 7U, "new copy wins, boot_count saved with it");
}

static void regress_nvs_corrupt_entry(void)
{
    old_board(9U);
    nvs_mock_sector(0U)[HDR_BYTES + 40U] ^= 1U;      /* entry 0 ("light") */
    nvs_mock_reboot();
    REGRESS_ASSERT(str_is("wifi_ssid", "HomeNet") && str_is("wifi_pass", "goodpass1") && u32_of("boot_count") == 6U,
                   "a corrupt entry hides no other entry");
}

static void regress_nvs_power_cuts(void)
{
    old_board(9U);
    power_cut_sweep("power cut during the first save after an upgrade");

    old_board(9U);
    (void)nvs_set_u32("light", 1U);
    (void)nvs_commit();
    (void)nvs_set_u32("light", 7U);
    (void)nvs_commit();
    power_cut_sweep("power cut with a copy in both sectors");

    old_board(0xFFFFFFFFU);
    power_cut_sweep("power cut across sequence wrap-around");

    /* First save on blank flash: nothing or everything */
    nvs_mock_reset();
    image_save();
    bool done = false;
    bool torn = false;
    for (uint32_t budget = 0U; budget < NVS_FLASH_SECTOR_SIZE && !done; budget++)
    {
        image_load();
        change_all();
        nvs_mock_power_cut(budget);
        done = (nvs_commit() == NVS_OK);
        nvs_mock_reboot();
        uint32_t v;
        torn = torn || !(is_new_state() || (!done && nvs_get_u32("light", &v) == NVS_ERR_NOT_FOUND));
    }
    REGRESS_ASSERT(done && !torn, "power cut during the very first save");

    /* Format: old store or empty store, and afterwards no password left in flash */
    old_board(9U);
    image_save();
    done = false;
    torn = false;
    for (uint32_t budget = 0U; budget < NVS_FLASH_SECTOR_SIZE && !done; budget++)
    {
        image_load();
        nvs_mock_power_cut(budget);
        done = (nvs_erase_all() == NVS_OK);
        nvs_mock_reboot();
        uint32_t v;
        bool empty = nvs_get_u32("light", &v) == NVS_ERR_NOT_FOUND;
        settle();
        torn = torn || !(empty ? !flash_contains("goodpass1") : (!done && is_old_state()));
    }
    REGRESS_ASSERT(done && !torn && !flash_contains("goodpass1"), "nvs_erase_all is atomic and leaves no copy");
}

static void regress_nvs_damaged_copy(void)
{
    old_board(9U);
    change_all();
    (void)nvs_commit();                              /* sector 1 */
    nvs_mock_sector(1U)[HDR_BYTES + 40U] ^= 1U;
    nvs_mock_reboot();
    REGRESS_ASSERT(is_old_state(), "a damaged newer copy loses to a complete older one");
}

static void regress_nvs_io_errors(void)
{
    static const nvs_mock_op_t ops[] = { NVS_MOCK_ERASE, NVS_MOCK_WRITE, NVS_MOCK_READ };
    for (uint32_t i = 0U; i < 3U; i++)
    {
        old_board(9U);
        change_all();
        nvs_mock_fail(ops[i], 0U);
        REGRESS_ASSERT(nvs_commit() == NVS_ERR_FLASH_IO && nvs_commit_pending(),
                       "a failed commit is reported and stays pending");
        nvs_mock_clear_faults();
        nvs_mock_reboot();
        REGRESS_ASSERT(is_old_state() || (ops[i] == NVS_MOCK_READ && is_new_state()), "flash keeps a full copy");
    }

    old_board(9U);
    change_all();
    nvs_mock_fail(NVS_MOCK_ERASE, 0U);
    uint64_t t = 1000000U;
    for (uint32_t i = 0U; i < 1000U; i++)
    {
        nvs_tick(t + i);
    }
    REGRESS_ASSERT(erases() == 1U, "no tight retry loop");
    nvs_tick(t + 1000U + NVS_RETRY_MIN_US);
    REGRESS_ASSERT(erases() == 2U, "retried after the delay");
    nvs_tick(t + 2000U + NVS_RETRY_MIN_US);
    nvs_tick(t + 2000U + 2U * NVS_RETRY_MIN_US);
    REGRESS_ASSERT(erases() == 2U, "the delay grows");
    nvs_mock_clear_faults();
    nvs_tick(t + 3000U + 4U * NVS_RETRY_MIN_US);
    REGRESS_ASSERT(!nvs_commit_pending(), "written once flash works again");
    nvs_mock_reboot();
    REGRESS_ASSERT(is_new_state(), "the retried change persisted");

    /* A store that cannot be read is neither used as blank nor overwritten */
    old_board(9U);
    image_save();
    nvs_mock_fail(NVS_MOCK_READ, 0U);
    REGRESS_ASSERT(nvs_init() == NVS_ERR_FLASH_IO, "read failure reported");
    nvs_mock_clear_faults();
    change_all();
    REGRESS_ASSERT(nvs_commit() == NVS_ERR_FLASH_IO && nvs_erase_all() == NVS_ERR_FLASH_IO &&
                   erases() == 0U && image_unchanged(0U) && image_unchanged(1U), "no write after a failed load");
    REGRESS_ASSERT(nvs_init() == NVS_OK && is_old_state(), "reading again recovers");
}

/* A deleted password must not stay readable in the other sector */
static void regress_nvs_erase_key_scrubs(void)
{
    old_board(9U);
    nvs_mock_reboot();
    REGRESS_ASSERT(flash_contains("goodpass1"), "Password is stored before the deletion");
    REGRESS_ASSERT(nvs_erase_key("wifi_pass") == NVS_OK && nvs_commit() == NVS_OK, "Key deleted");
    settle();
    REGRESS_ASSERT(!flash_contains("goodpass1"), "Deleted password is gone from every sector");
    nvs_mock_reboot();
    char val[NVS_VAL_MAX_LEN];
    REGRESS_ASSERT(nvs_get_str("wifi_ssid", val, sizeof(val)) == NVS_OK && strcmp(val, "HomeNet") == 0,
                   "Other keys survive the deletion");
}

/* A copy with the password in every sector */
static void fill_rotation(void)
{
    old_board(9U);
    for (uint32_t i = 0U; i < SECTORS + 3U; i++)
    {
        (void)nvs_set_u32("light", i);
        (void)nvs_commit();
    }
}

static uint32_t copies_of(const char *text)
{
    size_t len = strlen(text);
    uint32_t copies = 0U;
    for (uint32_t s = 0U; s < SECTORS; s++)
    {
        for (size_t i = 0U; i + len <= NVS_FLASH_SECTOR_SIZE; i++)
        {
            if (memcmp(nvs_mock_sector(s) + i, text, len) == 0)
            {
                copies++;
                break;
            }
        }
    }
    return copies;
}

#define SECOND_US       1000000ULL
#define DAY_SECONDS     86400U

/* One main loop pass a second while something keeps changing `key`; returns the time reached */
static uint64_t churn(const char *key, uint64_t t, uint32_t seconds)
{
    for (uint32_t i = 0U; i < seconds; i++)
    {
        (void)nvs_set_str(key, (i & 1U) ? "alternate-1" : "alternate-2");
        t += SECOND_US;
        nvs_tick(t);
    }
    return t;
}

/* Main loop passes `step` apart */
static uint64_t ticks(uint64_t t, uint32_t count, uint64_t step)
{
    for (uint32_t i = 0U; i < count; i++)
    {
        t += step;
        nvs_tick(t);
    }
    return t;
}

/* Settings changed without end (POST /api/v1/mqtt) cost a bounded number of erases */
static void regress_nvs_wear_limit(void)
{
    const uint32_t per_day = DAY_SECONDS * SECOND_US / NVS_COMMIT_REFILL_US;
    old_board(9U);
    uint64_t t = SECOND_US;
    (void)nvs_set_str("wifi_ssid", "NewNet");
    nvs_tick(t);
    (void)nvs_set_u32("mqtt_port", 1884U);
    nvs_tick(t + 1U);
    REGRESS_ASSERT(erases() == 2U && !nvs_commit_pending(), "setup changes are saved at once");

    t = churn("mqtt_user", t, DAY_SECONDS);
    REGRESS_ASSERT(erases() >= per_day && erases() <= per_day + NVS_COMMIT_BURST,
                   "a day of changes: the burst, then one erase a minute");
    (void)nvs_set_str("mqtt_user", "last-value");
    t = ticks(t, 120U, SECOND_US);
    REGRESS_ASSERT(!nvs_commit_pending(), "the waiting change is written");
    nvs_mock_reboot();
    REGRESS_ASSERT(str_is("mqtt_user", "last-value"), "the last value wins");

    /* A spent allowance, across a wrap of the clock */
    nvs_mock_reset();
    t = churn("mqtt_user", UINT64_MAX - 100U * SECOND_US, 40U);
    uint32_t spent = erases();
    t = churn("mqtt_user", t, 600U);
    REGRESS_ASSERT(erases() >= spent + 9U && erases() <= spent + 11U, "the refill goes on across the wrap");

    /* The direct commit does not wait */
    (void)nvs_set_str("mqtt_user", "typed-in");
    REGRESS_ASSERT(nvs_commit() == NVS_OK && !nvs_commit_pending(), "nvs_commit writes at once");

    /* The gate's 60 s start when the limit allows the commit, not while the change waits for it */
    nvs_mock_reset();
    t = SECOND_US;
    for (uint32_t i = 0U; i < NVS_COMMIT_BURST; i++)
    {
        (void)nvs_set_u32("light", i);
        t = ticks(t, 1U, 1U);
    }
    (void)nvs_set_u32("light", 100U);
    nvs_set_commit_gate(gate_busy);
    t = ticks(t, 90U, SECOND_US);
    REGRESS_ASSERT(erases() == NVS_COMMIT_BURST, "a busy gate is honoured after a wait for the limit");
    t = ticks(t, 40U, SECOND_US);
    REGRESS_ASSERT(erases() == NVS_COMMIT_BURST + 1U, "and overridden in time");
    nvs_set_commit_gate(NULL);
}

/* A replaced password must not stay readable in the other sectors */
static void regress_nvs_secret_change(void)
{
    static const char *const keys[] = { "wifi_pass", "mqtt_pass" };
    for (uint32_t k = 0U; k < 2U; k++)
    {
        old_board(9U);
        (void)nvs_set_str(keys[k], "first-secret");
        (void)nvs_commit();
        (void)nvs_set_str(keys[k], "second-secret");
        nvs_tick(SECOND_US);
        (void)ticks(SECOND_US, 2U * SECTORS, 1U);
        REGRESS_ASSERT(!flash_contains("first-secret") && str_is(keys[k], "second-secret"),
                       "no copy of the replaced password is left");
        nvs_mock_reboot();
        REGRESS_ASSERT(str_is(keys[k], "second-secret") && str_is("wifi_ssid", "HomeNet"), "the live copy stays");
    }

    /* Nothing else starts an erasing: a new password, another value, a change undone in time */
    old_board(9U);
    (void)nvs_set_str("mqtt_pass", "first-secret");
    (void)nvs_set_u32("light", 8U);
    (void)nvs_commit();
    settle();
    REGRESS_ASSERT(erases() == 1U, "no erasing for a first password or an ordinary value");
    (void)nvs_set_str("wifi_pass", "unproven-pass");
    (void)nvs_set_str("wifi_pass", "goodpass1");
    (void)nvs_commit();
    settle();
    REGRESS_ASSERT(erases() == 1U && !nvs_commit_pending(), "an undone password change writes nothing");

    /* A commit that fails, then the change is undone: the failed copy does not keep the password */
    (void)nvs_set_str("wifi_pass", "leaked-pass");
    nvs_mock_fail(NVS_MOCK_READ, 0U);
    (void)nvs_commit();
    nvs_mock_clear_faults();
    (void)nvs_set_str("wifi_pass", "goodpass1");
    REGRESS_ASSERT(nvs_commit() == NVS_OK, "written again");
    settle();
    REGRESS_ASSERT(!flash_contains("leaked-pass"), "the password of the failed copy is gone");

    /* Power lost after any number of the erases, the last one torn: the next boot finishes */
    fill_rotation();
    (void)nvs_set_str("wifi_pass", "newpass22");
    (void)nvs_commit();
    image_save();
    bool left = false;
    for (uint32_t cut = 0U; cut < SECTORS; cut++)
    {
        image_load();
        nvs_mock_power_cut(cut);
        settle();
        nvs_mock_reboot();
        settle();
        left = left || flash_contains("goodpass1") || !str_is("wifi_pass", "newpass22") ||
               !str_is("wifi_ssid", "HomeNet");
    }
    REGRESS_ASSERT(!left, "an interrupted erasing after a password change resumes at boot");

    /* Power cut during the commit that replaces the password */
    fill_rotation();
    image_save();
    bool done = false;
    bool torn = false;
    for (uint32_t budget = 0U; budget < NVS_FLASH_SECTOR_SIZE && !done; budget++)
    {
        image_load();
        (void)nvs_set_str("wifi_pass", "newpass22");
        nvs_mock_power_cut(budget);
        done = (nvs_commit() == NVS_OK);
        nvs_mock_reboot();
        settle();
        torn = torn || !(str_is("wifi_pass", "newpass22") ? !flash_contains("goodpass1")
                                                          : (!done && str_is("wifi_pass", "goodpass1")));
    }
    REGRESS_ASSERT(done && !torn, "old password, or the new one and no old copy");
}

/* Erasing passes are limited too: later, never forgotten */
static void regress_nvs_scrub_limit(void)
{
    static const char *const pass[] = { "secret-zero", "secret-one", "secret-two", "secret-three" };
    fill_rotation();
    (void)nvs_set_str("mqtt_pass", pass[0]);
    (void)nvs_commit();
    nvs_mock_reboot();
    uint64_t t = SECOND_US;
    for (uint32_t i = 1U; i <= NVS_SCRUB_BURST; i++)
    {
        (void)nvs_set_str("mqtt_pass", pass[i]);
        t = ticks(t, 2U * SECTORS, 1U);
        REGRESS_ASSERT(!flash_contains(pass[i - 1U]), "the first password changes are erased at once");
    }
    (void)nvs_set_str("mqtt_pass", pass[3]);
    t = ticks(t, 2U * SECTORS, 1U);
    REGRESS_ASSERT(!nvs_commit_pending() && flash_contains(pass[2]), "the next one waits for its erasing");

    image_save();
    image_load();                                    /* a restart while it waits */
    settle();
    REGRESS_ASSERT(!flash_contains(pass[2]) && str_is("mqtt_pass", pass[3]), "a restart does not forget it");

    image_load();
    nvs_mock_reboot();
    /* The same state without a restart: spend the passes again, then wait */
    t = SECOND_US;
    for (uint32_t i = 0U; i < NVS_SCRUB_BURST + 1U; i++)
    {
        (void)nvs_set_str("mqtt_pass", pass[i]);
        t = ticks(t, 2U * SECTORS, 1U);
    }
    REGRESS_ASSERT(flash_contains(pass[NVS_SCRUB_BURST - 1U]), "waiting");
    t = ticks(t, 2U * SECTORS, NVS_SCRUB_INTERVAL_US / SECTORS);
    REGRESS_ASSERT(!flash_contains(pass[NVS_SCRUB_BURST - 1U]), "erased when the interval is over");

    /* nvs_erase_all is the operator's: its old copies go now, however many passes were spent */
    (void)nvs_set_str("mqtt_pass", pass[3]);
    (void)nvs_commit();
    REGRESS_ASSERT(nvs_erase_all() == NVS_OK, "format");
    (void)ticks(t, 2U * SECTORS, 1U);
    REGRESS_ASSERT(!flash_contains("secret-"), "format erases at once");

    /* A password changed without end: bounded erases, and the erasing still happens */
    fill_rotation();
    (void)nvs_set_str("mqtt_pass", "first-secret");
    (void)nvs_commit();
    nvs_mock_reboot();
    t = churn("mqtt_pass", SECOND_US, DAY_SECONDS);
    const uint32_t commits = DAY_SECONDS * SECOND_US / NVS_COMMIT_REFILL_US + NVS_COMMIT_BURST;
    const uint32_t passes = DAY_SECONDS * SECOND_US / NVS_SCRUB_INTERVAL_US + NVS_SCRUB_BURST;
    REGRESS_ASSERT(erases() <= commits + passes * SECTORS, "erases stay within the two limits");
    REGRESS_ASSERT(!flash_contains("first-secret"), "old copies are erased although changes never stop");
}

static void regress_nvs_rotation(void)
{
    fill_rotation();
    REGRESS_ASSERT(erases() == SECTORS + 3U && copies_of("goodpass1") == SECTORS, "commits rotate over every sector");
    nvs_mock_reboot();
    REGRESS_ASSERT(u32_of("light") == SECTORS + 2U && str_is("wifi_pass", "goodpass1"), "the newest copy wins");

    old_board(0xFFFFFFF0U);
    bool lost = false;
    for (uint32_t i = 0U; i < 2U * SECTORS; i++)
    {
        (void)nvs_set_u32("light", 100U + i);
        (void)nvs_commit();
        nvs_mock_reboot();
        lost = lost || u32_of("light") != 100U + i;
    }
    REGRESS_ASSERT(!lost, "the newest of 32 copies wins across sequence wrap-around");

    /* A sector that cannot be read may hold the newest copy */
    fill_rotation();
    image_save();
    nvs_mock_fail(NVS_MOCK_READ, SECTORS / 2U);
    REGRESS_ASSERT(nvs_init() == NVS_ERR_FLASH_IO, "read failure in a later sector reported");
    nvs_mock_clear_faults();
    change_all();
    REGRESS_ASSERT(nvs_commit() == NVS_ERR_FLASH_IO && erases() == 0U, "no write after a partial load");
}

static void regress_nvs_scrub(void)
{
    old_board(9U);
    (void)nvs_erase_key("wifi_pass");
    (void)nvs_commit();
    settle();
    REGRESS_ASSERT(erases() == 2U && !flash_contains("goodpass1"), "only used sectors are erased");

    fill_rotation();
    REGRESS_ASSERT(nvs_erase_key("wifi_pass") == NVS_OK && nvs_commit() == NVS_OK && erases() == SECTORS + 4U,
                   "the commit itself erases one sector");
    nvs_set_commit_gate(gate_busy);
    settle();
    REGRESS_ASSERT(erases() == SECTORS + 4U, "no erase while the gate is busy");
    nvs_set_commit_gate(NULL);
    bool bursts = false;
    for (uint32_t i = 0U; i < 2U * SECTORS; i++)
    {
        uint32_t before = erases();
        nvs_tick(2000000000ULL + i);
        bursts = bursts || erases() > before + 1U;
    }
    REGRESS_ASSERT(!bursts && erases() == 2U * SECTORS + 3U && !flash_contains("goodpass1"),
                   "one erase per tick until no copy is left");
    settle();
    REGRESS_ASSERT(erases() == 2U * SECTORS + 3U, "the erasing ends");

    /* Power lost after any number of those erases, the last one torn: the next boot finishes */
    fill_rotation();
    (void)nvs_erase_key("wifi_pass");
    (void)nvs_commit();
    image_save();
    bool left = false;
    for (uint32_t cut = 0U; cut < SECTORS; cut++)
    {
        image_load();
        nvs_mock_power_cut(cut);
        settle();
        nvs_mock_reboot();
        settle();
        left = left || flash_contains("goodpass1") || !str_is("wifi_ssid", "HomeNet");
    }
    REGRESS_ASSERT(!left, "an interrupted erasing resumes at boot");

    /* A sector that fails to erase does not stop the others, and is tried again */
    image_load();
    nvs_mock_fail(NVS_MOCK_ERASE, 3U);
    settle();
    nvs_mock_clear_faults();
    REGRESS_ASSERT(copies_of("goodpass1") == SECTORS - 4U, "erasing fails after three sectors");
    for (uint32_t i = 0U; i < 2U * SECTORS; i++)
    {
        nvs_tick(1000000000ULL + NVS_RETRY_MIN_US + 2U * SECTORS + i);
    }
    REGRESS_ASSERT(!flash_contains("goodpass1"), "the failed pass is repeated");
}

/* A commit reported as failed must not come back */
static void regress_nvs_failed_commit(void)
{
    old_board(9U);
    change_all();
    nvs_mock_fail(NVS_MOCK_READ, 0U);                /* only the read-back fails */
    (void)nvs_commit();
    nvs_mock_reboot();
    REGRESS_ASSERT(is_old_state(), "no complete copy stays behind a failed commit");

    /* The same, and the copy cannot be invalidated either; then the change is undone */
    old_board(9U);
    (void)nvs_set_u32("light", 8U);
    nvs_mock_fail(NVS_MOCK_READ, 0U);
    nvs_mock_fail(NVS_MOCK_WRITE, 2U);
    REGRESS_ASSERT(nvs_commit() == NVS_ERR_FLASH_IO, "commit failed");
    nvs_mock_clear_faults();
    (void)nvs_set_u32("light", 7U);
    REGRESS_ASSERT(nvs_commit() == NVS_OK, "written although it equals the last good copy");
    nvs_mock_reboot();
    REGRESS_ASSERT(u32_of("light") == 7U, "the undone value stays undone");
}

static void regress_nvs_entry_bounds(void)
{
    for (uint32_t i = 0U; i < 2U; i++)
    {
        old_board(9U);
        nvs_entry_t ent;
        uint8_t *at = nvs_mock_sector(0U) + HDR_BYTES;
        memcpy(&ent, at, sizeof(ent));
        if (i == 0U)
        {
            ent.val_len = NVS_VAL_MAX_LEN + 1U;
        }
        else
        {
            memset(ent.key, 'k', sizeof(ent.key));
        }
        ent.crc32 = crc32_ref(&ent, offsetof(nvs_entry_t, crc32));
        memcpy(at, &ent, sizeof(ent));
        nvs_mock_reboot();
        nvs_stats_t st;
        (void)nvs_get_stats(&st);
        REGRESS_ASSERT(st.total_keys == 4U - 1U && str_is("wifi_ssid", "HomeNet"),
                       i == 0U ? "over-long value refused" : "key without NUL refused");
    }
}

/* Changing all day costs one save a minute, and the last change is always saved */
static void regress_light_save_interval(void)
{
    nvs_mock_reset();
    const uint64_t t = 1000000ULL;
    const uint64_t s = 1000000ULL;
    uint32_t first = 0U;
    uint32_t word = 0U;
    light_init(t);
    light_toggle_local(t);
    light_tick(t + LIGHT_NVS_SETTLE_US);
    REGRESS_ASSERT(nvs_get_u32(LIGHT_NVS_KEY, &first) == NVS_OK, "first change saved after the settle time");
    light_toggle_local(t + 20U * s);
    light_tick(t + LIGHT_NVS_SETTLE_US + LIGHT_NVS_MIN_INTERVAL_US - 1U);
    REGRESS_ASSERT(nvs_get_u32(LIGHT_NVS_KEY, &word) == NVS_OK && word == first, "no second save within a minute");
    light_tick(t + LIGHT_NVS_SETTLE_US + LIGHT_NVS_MIN_INTERVAL_US);
    REGRESS_ASSERT(nvs_get_u32(LIGHT_NVS_KEY, &word) == NVS_OK && word != first, "saved once the minute is over");
    light_toggle_local(t + 200U * s);
    light_tick(t + 200U * s + LIGHT_NVS_SETTLE_US);
    REGRESS_ASSERT(nvs_get_u32(LIGHT_NVS_KEY, &word) == NVS_OK && word == first, "after a quiet time: 10 s as before");
}

static void regress_ota_unreadable_record(void)
{
    static uint8_t before[2][OTA_FLASH_SECTOR_SIZE];
    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);
    (void)ota_mark_valid();                          /* the newest record is in sector 0 */
    memcpy(before[0], ota_mock_get_flash_ptr(OTA_DATA_SECTOR_0_OFFSET), OTA_FLASH_SECTOR_SIZE);
    memcpy(before[1], ota_mock_get_flash_ptr(OTA_DATA_SECTOR_1_OFFSET), OTA_FLASH_SECTOR_SIZE);
    ota_mock_fail(true, false, false);
    (void)ota_init();
    ota_mock_fail(false, false, false);
    REGRESS_ASSERT(ota_switch_slot(OTA_SLOT_1) == OTA_ERR_FLASH_IO && ota_rollback() == OTA_ERR_FLASH_IO,
                   "no switch or rollback after a failed record read");
    REGRESS_ASSERT(memcmp(before[0], ota_mock_get_flash_ptr(OTA_DATA_SECTOR_0_OFFSET), OTA_FLASH_SECTOR_SIZE) == 0 &&
                   memcmp(before[1], ota_mock_get_flash_ptr(OTA_DATA_SECTOR_1_OFFSET), OTA_FLASH_SECTOR_SIZE) == 0,
                   "both record sectors untouched");
}

static void regress_ota_record_crc(void)
{
    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);               /* sector 1, newer than the factory record */
    ota_mock_get_flash_ptr(OTA_DATA_SECTOR_1_OFFSET)[offsetof(ota_select_t, crc32)] ^= 1U;
    ota_mock_reboot();
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_0 && ota_get_slot_state(OTA_SLOT_0) == OTA_STATE_VALID,
                   "a record with a wrong CRC is ignored");
}

static void regress_ota_write_errors(void)
{
    for (uint32_t i = 0U; i < 2U; i++)
    {
        ota_mock_reset();
        ota_mock_fail(false, i == 0U, i == 1U);
        REGRESS_ASSERT(ota_switch_slot(OTA_SLOT_1) == OTA_ERR_FLASH_IO, "failed switch is reported");
        REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_0 && ota_get_slot_state(OTA_SLOT_0) == OTA_STATE_VALID,
                       "RAM state unchanged after a failed write");
        ota_mock_fail(false, false, false);
        (void)ota_init();
        REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_0, "flash agrees after a reload");

        REGRESS_ASSERT(ota_switch_slot(OTA_SLOT_1) == OTA_OK, "switch");
        ota_mock_fail(false, i == 0U, i == 1U);
        REGRESS_ASSERT(ota_mark_valid() == OTA_ERR_FLASH_IO && ota_get_slot_state(OTA_SLOT_1) == OTA_STATE_TESTING,
                       "failed mark-valid");
        REGRESS_ASSERT(ota_rollback() == OTA_ERR_FLASH_IO && ota_get_active_slot() == OTA_SLOT_1, "failed rollback");
    }

    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);
    ota_mock_fail(true, false, false);
    REGRESS_ASSERT(ota_init() == OTA_ERR_FLASH_IO, "read failure reported");
    ota_mock_fail(false, false, false);
    (void)ota_init();
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_1, "an unreadable record is not replaced by a factory one");
}

static void regress_ota_rollback(void)
{
    ota_status_report_t rep;
    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);
    for (uint32_t boot = 1U; boot <= OTA_MAX_TEST_BOOTS; boot++)
    {
        ota_mock_reboot();
        (void)ota_init();                            /* the self-test calls it again: not a boot */
        (void)ota_get_status(&rep);
        REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_1 && ota_get_slot_state(OTA_SLOT_1) == OTA_STATE_TESTING &&
                       rep.boot_attempts == boot, "unconfirmed boots are counted across resets");
    }
    ota_mock_reboot();
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_0 && ota_get_slot_state(OTA_SLOT_0) == OTA_STATE_VALID,
                   "the boot after the last attempt rolls back");
    ota_mock_reboot();
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_0, "rollback persisted");

    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);
    ota_mock_reboot();
    (void)ota_mark_valid();
    for (uint32_t i = 0U; i < 2U * OTA_MAX_TEST_BOOTS; i++)
    {
        ota_mock_reboot();
    }
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_1 && ota_get_slot_state(OTA_SLOT_1) == OTA_STATE_VALID,
                   "a confirmed slot stays");

    /* The count goes to alternating sectors: losing the newest record only loses one attempt */
    ota_mock_reset();
    (void)ota_switch_slot(OTA_SLOT_1);
    ota_mock_reboot();
    ota_mock_reboot();
    ota_mock_corrupt_select(1U);
    ota_mock_reboot();
    REGRESS_ASSERT(ota_get_active_slot() == OTA_SLOT_1 && ota_get_slot_state(OTA_SLOT_1) == OTA_STATE_TESTING,
                   "a torn count write keeps the previous record");
}

static char s_console[2048];

static void capture_console(const char *s)
{
    size_t n = strlen(s_console);
    snprintf(s_console + n, sizeof(s_console) - n, "%s", s);
}

/* `nvs list` and `nvs get` do not show passwords */
static void regress_nvs_secret_masked(void)
{
    nvs_mock_reset();
    (void)nvs_init();
    (void)nvs_set_str("wifi_pass", "hunter2hunter2");
    (void)nvs_set_str("mqtt_pass", "topsecretmqtt");
    (void)nvs_set_str("wifi_ssid", "homenet");

    s_console[0] = '\0';
    g_host_console_hook = capture_console;
    char list[] = "nvs list";
    shell_execute(list);
    char get[] = "nvs get wifi_pass";
    shell_execute(get);
    char get_ssid[] = "nvs get wifi_ssid";
    shell_execute(get_ssid);
    g_host_console_hook = NULL;

    REGRESS_ASSERT(strstr(s_console, "hunter2hunter2") == NULL && strstr(s_console, "topsecretmqtt") == NULL,
                   "no password on the console");
    REGRESS_ASSERT(strstr(s_console, "NVS [wifi_pass] = ********") != NULL, "get shows the mask");
    REGRESS_ASSERT(strstr(s_console, "homenet") != NULL, "other values as before");
    (void)nvs_erase_all();
}

void regress_storage(void)
{
    printf("  [TEST] regressions: storage...\n");
    regress_nvs_upgrade_and_boot();
    regress_nvs_corrupt_entry();
    regress_nvs_power_cuts();
    regress_nvs_damaged_copy();
    regress_nvs_io_errors();
    regress_nvs_erase_key_scrubs();
    regress_nvs_secret_masked();
    regress_nvs_rotation();
    regress_nvs_scrub();
    regress_nvs_wear_limit();
    regress_nvs_secret_change();
    regress_nvs_scrub_limit();
    regress_nvs_failed_commit();
    regress_nvs_entry_bounds();
    regress_light_save_interval();
    regress_ota_write_errors();
    regress_ota_rollback();
    regress_ota_unreadable_record();
    regress_ota_record_crc();

    /* The suite shares the mocks: leave them blank */
    nvs_mock_reset();
    ota_mock_reset();
}

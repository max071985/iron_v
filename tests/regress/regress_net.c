/* Regression tests: net */
#include <string.h>
#include "regress.h"
#include "mdns.h"

/* One query with qdcount questions in body (which starts at packet offset 12) */
static mdns_status_t rn_mdns(uint16_t qdcount, const uint8_t *body, uint16_t len)
{
    static uint8_t q[1472];
    memset(q, 0, sizeof(q));
    q[5] = (uint8_t)qdcount;
    memcpy(&q[12], body, len);
    return mdns_process_query(q, (uint16_t)(12U + len), 0x0A000032U, MDNS_PORT);
}

static void rn_mdns_compression(void)
{
    mdns_init();

    const uint8_t self[] = { 0xC0, 0x0C, 0, 1, 0, 1 };
    REGRESS_ASSERT(rn_mdns(1U, self, sizeof(self)) == MDNS_ERR_CORRUPT_FRAME, "self-pointer dropped");

    const uint8_t mutual[] = { 0xC0, 0x12, 0, 1, 0, 1, 0xC0, 0x0C, 0, 1, 0, 1 };
    REGRESS_ASSERT(rn_mdns(2U, mutual, sizeof(mutual)) == MDNS_ERR_CORRUPT_FRAME,
                   "two names pointing at each other dropped");

    /* Question "<host>.local" reached through 200 forward pointers */
    static uint8_t b[600];
    const char *host = mdns_get_hostname();
    size_t hlen = strlen(host);
    size_t n = 6U;
    b[0] = 0xC0; b[1] = 18U; b[2] = 0; b[3] = 1; b[4] = 0; b[5] = 1;
    for (uint32_t i = 0U; i < 200U; i++)
    {
        uint32_t next = 12U + (uint32_t)n + 2U;
        b[n++] = (uint8_t)(0xC0U | (next >> 8U));
        b[n++] = (uint8_t)next;
    }
    b[n++] = (uint8_t)hlen;
    memcpy(&b[n], host, hlen);
    n += hlen;
    memcpy(&b[n], "\x05local", 7U);
    n += 7U;
    REGRESS_ASSERT(rn_mdns(1U, b, (uint16_t)n) == MDNS_ERR_CORRUPT_FRAME, "200-hop forward chain dropped");

    const uint8_t fwd[] = { 0xC0, 0x12, 0, 1, 0, 1, 1, 'a', 0 };
    REGRESS_ASSERT(rn_mdns(1U, fwd, sizeof(fwd)) == MDNS_ERR_CORRUPT_FRAME, "forward pointer dropped");

    /* Valid: "x.local" PTR, then "<host>" + pointer to the first question's "local" label */
    n = 0U;
    memcpy(&b[n], "\x01x\x05local\0\0\x0c\0\x01", 13U);
    n += 13U;
    b[n++] = (uint8_t)hlen;
    memcpy(&b[n], host, hlen);
    n += hlen;
    b[n++] = 0xC0; b[n++] = 14U; b[n++] = 0; b[n++] = 1; b[n++] = 0; b[n++] = 1;
    REGRESS_ASSERT(rn_mdns(2U, b, (uint16_t)n) == MDNS_OK, "compressed query still answered");

    mdns_init();
}

void regress_net(void)
{
    printf("  [TEST] regressions: net...\n");
    rn_mdns_compression();
}

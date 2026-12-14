/* Host test of conf_pads_place_fakes() (source/conf.c) */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "conf.h"

static const bdaddr_t fakes[2] = { {.b = {0xFE,0xED,0xBA,0xDF,0x00,0xD0}}, {.b = {0xFE,0xED,0xBA,0xDF,0x00,0xD1}} };

static void put_real(struct conf_pads_setting *p, int i, u8 id)
{
    memset(&p->registered[i], 0, sizeof(p->registered[i]));
    for (int j = 0; j < 6; j++) p->registered[i].bdaddr.b[j] = 0x10 * j + id;
    snprintf(p->registered[i].name, 64, "Nintendo RVL-CNT-01 real %d", id);
}
static void put_fake(struct conf_pads_setting *p, int i, int f)
{
    memset(&p->registered[i], 0, sizeof(p->registered[i]));
    baswap(&p->registered[i].bdaddr, (bdaddr_t *)&fakes[f]);
    strcpy(p->registered[i].name, "Nintendo RVL-CNT-01 (Fake Wiimote 0)");
    p->registered[i].name[34] += f;
}
static int is_real(struct conf_pads_setting *p, int i, u8 id)
{
    return p->registered[i].bdaddr.b[0] == id && p->registered[i].bdaddr.b[5] == 0x50 + id;
}
static int is_fake(struct conf_pads_setting *p, int i, int f)
{
    bdaddr_t b;
    baswap(&b, &p->registered[i].bdaddr);
    return bacmp(&b, &fakes[f]) == 0 && !memcmp(p->registered[i].name, "Nintendo RVL-CNT-01", 19) &&
           p->registered[i].name[34] == '0' + f;
}

int main(void)
{
    static struct conf_pads_setting p, before;
    int changed, missing;

    /* Empty: both fakes at the start */
    memset(&p, 0, sizeof(p));
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(!missing && changed && p.num_registered == 2 && is_fake(&p, 0, 0) && is_fake(&p, 1, 1));

    /* Already right: nothing written */
    before = p;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(!missing && !changed && !memcmp(&p, &before, sizeof(p)));

    /* Real remotes synced after the fakes stay where they are */
    put_real(&p, 2, 1); put_real(&p, 3, 2); p.num_registered = 4; before = p;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(!missing && !changed && !memcmp(&p, &before, sizeof(p)));

    /* The old bug: 10 real remotes; the last two used to be overwritten */
    memset(&p, 0, sizeof(p));
    for (int i = 0; i < 10; i++) put_real(&p, i, i + 1);
    p.num_registered = 10; before = p;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(missing == 2 && !changed && !memcmp(&p, &before, sizeof(p)));

    /* 9 real: one fake fits, the real ones are kept */
    memset(&p, 0, sizeof(p));
    for (int i = 0; i < 9; i++) put_real(&p, i, i + 1);
    p.num_registered = 9;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(missing == 1 && changed && p.num_registered == 10 && is_fake(&p, 9, 0));
    for (int i = 0; i < 9; i++) assert(is_real(&p, i, i + 1));

    /* One fake already in the middle: the other is added at the end */
    memset(&p, 0, sizeof(p));
    put_real(&p, 0, 1); put_fake(&p, 1, 1); put_real(&p, 2, 2); p.num_registered = 3;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(!missing && changed && p.num_registered == 4 && is_real(&p, 0, 1) && is_fake(&p, 1, 1) &&
           is_real(&p, 2, 2) && is_fake(&p, 3, 0));

    /* Duplicates dropped, the rest moved up in order, freed places cleared */
    memset(&p, 0, sizeof(p));
    put_fake(&p, 0, 0); put_real(&p, 1, 1); put_fake(&p, 2, 0); put_fake(&p, 3, 1); put_real(&p, 4, 2);
    put_fake(&p, 5, 1); p.num_registered = 6;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(!missing && changed && p.num_registered == 4 && is_fake(&p, 0, 0) && is_real(&p, 1, 1) &&
           is_fake(&p, 2, 1) && is_real(&p, 3, 2));
    for (int i = 4; i < 6; i++)
        for (int j = 0; j < (int)sizeof(p.registered[i]); j++) assert(((u8 *)&p.registered[i])[j] == 0);

    /* A corrupt count is cut to the list's size */
    memset(&p, 0, sizeof(p));
    for (int i = 0; i < 10; i++) put_real(&p, i, i + 1);
    p.num_registered = 200;
    missing = conf_pads_place_fakes(&p, fakes, 2, &changed);
    assert(missing == 2 && changed && p.num_registered == 10);

    /* The active, Balance Board and unknown entries are never touched */
    memset(&p, 0, sizeof(p));
    memset(&p.active, 0x5A, sizeof(p.active) + sizeof(p.balance_board) + sizeof(p.unknown));
    conf_pads_place_fakes(&p, fakes, 2, &changed);
    for (u8 *b = (u8 *)&p.active; b < (u8 *)(&p + 1); b++) assert(*b == 0x5A);

    puts("conf tests PASSED");
    return 0;
}

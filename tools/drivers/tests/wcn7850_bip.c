/* SPDX-License-Identifier: BSD-3-Clause */
#include "wcn_bip.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    struct wcn_bip bip={0};
    struct wcn_bip_key key={0};
    uint8_t kde[30]={0xdd,28,0,15,172,9,4,0,5};
    memset(kde+14,0x66,16);
    for (unsigned length=2;length<sizeof(kde);length++)
        assert(wcn_bip_extract(kde,length,&key)==-EBADMSG);
    assert(!key.id);
    assert(wcn_bip_extract(kde,sizeof(kde),&key)==1);
    assert(key.id==4 && key.ipn==5);
    wcn_bip_install(&bip,&key);
    assert(!key.id && !key.material[0]);

    /* Authenticated multicast disassociation at IPN 8. MIC cross-checked
     * with OpenSSL AES-CMAC over masked FC, the addresses, body and MMIE. */
    uint8_t frame[]={
        0xa0,0,0,0, 0xff,0xff,0xff,0xff,0xff,0xff,
        2,0,0,0,0,2, 2,0,0,0,0,2, 0,0, 8,0,
        76,16,4,0,8,0,0,0,0,0, 0xc7,0x3c,0x38,0xa2,0x23,0x6e,0xa8,0x85,
    };
    frame[1]=0x38; /* Masked flags do not change the MIC. */
    for (unsigned length=0;length<sizeof(frame);length++)
        assert(!wcn_bip_receive(&bip,frame,length));
    frame[43]^=1;
    assert(!wcn_bip_receive(&bip,frame,sizeof(frame)) && bip.keys[0].ipn==5);
    frame[43]^=1;
    assert(wcn_bip_receive(&bip,frame,sizeof(frame))==26);
    assert(bip.keys[0].ipn==8);

    assert(wcn_bip_extract(kde,sizeof(kde),&key)==1);
    wcn_bip_install(&bip,&key);
    assert(bip.keys[0].ipn==8 && !wcn_bip_receive(&bip,frame,sizeof(frame)));

    uint8_t duplicate[60];
    memcpy(duplicate,kde,30);
    memcpy(duplicate+30,kde,30);
    assert(wcn_bip_extract(duplicate,sizeof(duplicate),&key)==-EBADMSG);
    kde[6]=3;
    assert(wcn_bip_extract(kde,sizeof(kde),&key)==-EBADMSG);
    wcn_bip_erase(&bip,sizeof(bip));
    assert(!wcn_bip_receive(&bip,frame,sizeof(frame)));
    puts("PASS: BIP-CMAC vector, masked header, IPN floor, duplicate reinstall, malformed KDE and erased association");
}

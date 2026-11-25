/* SPDX-License-Identifier: BSD-3-Clause */
#include "wcn_bip.h"
#include "rtw89_crypto.h"
#include <errno.h>
#include <string.h>

static unsigned le16(const uint8_t *p)
{
    return p[0] | (unsigned)p[1]<<8;
}

static uint64_t read_ipn(const uint8_t *p)
{
    uint64_t result=0;
    for (unsigned i=0;i<6;i++)
        result|=(uint64_t)p[i]<<(8*i);
    return result;
}

void wcn_bip_erase(void *data,size_t bytes)
{
    volatile uint8_t *p=data;
    while (bytes--)
        *p++=0;
}

int wcn_bip_extract(const void *data,size_t bytes,struct wcn_bip_key *key)
{
    const uint8_t *p=data;
    const uint8_t *igtk=NULL;
    const uint8_t selector[]={0x00,0x0f,0xac,9};
    while (bytes) {
        /* AES Key Wrap padding starts with a vendor IE of length zero,
         * or a lone 0xdd marker when only one byte of padding fits. */
        if (p[0]==0xdd && (bytes==1 || !p[1]))
            break;
        if (bytes<2 || p[1]>bytes-2)
            return -EBADMSG;
        unsigned length=p[1];
        if (p[0]==0xdd && length>=sizeof(selector) && !memcmp(p+2,selector,sizeof(selector))) {
            if (length!=28 || igtk)
                return -EBADMSG;
            igtk=p+6;
        }
        p+=2+length;
        bytes-=2+length;
    }
    if (!igtk)
        return 0;
    unsigned id=le16(igtk);
    if (id!=4 && id!=5)
        return -EBADMSG;
    key->id=id;
    key->ipn=read_ipn(igtk+2);
    memcpy(key->material,igtk+8,sizeof(key->material));
    return 1;
}

void wcn_bip_install(struct wcn_bip *bip,struct wcn_bip_key *key)
{
    if (key->id==4 || key->id==5) {
        struct wcn_bip_key *current=&bip->keys[key->id-4];
        if (current->id==key->id && rtw89_crypto_equal(current->material,key->material,16)) {
            if (key->ipn>current->ipn)
                current->ipn=key->ipn;
        } else {
            *current=*key;
        }
    }
    wcn_bip_erase(key,sizeof(*key));
}

size_t wcn_bip_receive(struct wcn_bip *bip,const void *frame,size_t bytes)
{
    const uint8_t *p=frame;
    const unsigned header=24;
    if (bytes<header+2+WCN_BIP_MMIE_BYTES || !(p[4]&1U) || (le16(p)&0xc70fU) || (p[22]&15U))
        return 0; /* Group management, version 0, no fragments or IV. */
    const uint8_t *mmie=p+bytes-WCN_BIP_MMIE_BYTES;
    if (mmie[0]!=76 || mmie[1]!=WCN_BIP_MMIE_BYTES-2)
        return 0;
    unsigned id=le16(mmie+2);
    if (id!=4 && id!=5)
        return 0;
    struct wcn_bip_key *key=&bip->keys[id-4];
    uint64_t ipn=read_ipn(mmie+4);
    if (key->id!=id || ipn<=key->ipn)
        return 0;

    uint8_t aad[20], mic[16];
    aad[0]=p[0];
    aad[1]=p[1]&~0x38U; /* Mask Retry, Power Management and More Data. */
    memcpy(aad+2,p+4,18);
    const uint8_t zero[8]={0};
    const uint8_t *pieces[]={aad,p+header,zero};
    const size_t sizes[]={sizeof(aad),bytes-header-sizeof(zero),sizeof(zero)};
    rtw89_aes_cmac_vector(key->material,3,pieces,sizes,mic);
    if (!rtw89_crypto_equal(mic,mmie+10,sizeof(zero)))
        return 0;
    key->ipn=ipn;
    return bytes-WCN_BIP_MMIE_BYTES;
}

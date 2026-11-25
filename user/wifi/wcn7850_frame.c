/* SPDX-License-Identifier: BSD-3-Clause */
#include "wcn7850_frame.h"
#include "uapi/a20/wcn7850_rx.h"
#include <endian.h>
#include <errno.h>
#include <string.h>
#include <stdint.h>

static unsigned get16(const void *p) {uint16_t n;memcpy(&n,p,2);return le16toh(n);}
static unsigned get32(const void *p) {uint32_t n;memcpy(&n,p,4);return le32toh(n);}
static void put16(void *p,unsigned n) {uint16_t v=htole16(n);memcpy(p,&v,2);}

int wcn_frame_receive(void *output,size_t capacity,const struct a20_wcn_rx *input,size_t bytes,bool *decrypted)
{
    if (!output || !input || !decrypted || bytes<sizeof(*input)+sizeof(struct wcn_hal_rx_desc_wcn7850))
        return -EINVAL;
    struct a20_wcn_rx info;memcpy(&info,input,sizeof(info));
    size_t offset=le16toh(info.payload_offset),length=le16toh(info.payload_bytes);
    if (info.decapsulation!=1 || info.tid>15 || info.decrypted>1 ||
        offset<sizeof(struct wcn_hal_rx_desc_wcn7850) || offset>sizeof(struct wcn_hal_rx_desc_wcn7850)+3 ||
        offset>bytes-sizeof(info) || length!=bytes-sizeof(info)-offset || length<24)
        return -EPROTO;
    struct wcn_hal_rx_desc_wcn7850 desc;memcpy(&desc,input->packet,sizeof(desc));
    unsigned end13=get32(&desc.msdu_end.info13),end14=get32(&desc.msdu_end.info14);
    unsigned mpdu4=get32(&desc.mpdu_start.info4),mpdu2=get32(&desc.mpdu_start.info2);
    const uint8_t *body=input->packet+offset;
    unsigned fc=get16(body),original=get16(&desc.mpdu_start.frame_ctrl);
    if (!(mpdu4&1U) || (fc&0xcU)!=8 || (original&0xcU)!=8 || (fc&3U) ||
        (fc&0x80U) || !(end14&(1U<<31)) ||
        ((get32(&desc.msdu_end.info11)>>8)&3U)!=1 ||
        (get32(&desc.msdu_end.info10)&0x3fffU)!=length ||
        sizeof(desc)+((get16(&desc.msdu_end.info5)>>10)&3U)!=offset)
        return -EPROTO;
    unsigned header=(fc&0x300U)==0x300U?30:24;
    if (length<header) return -EPROTO;
    bool qos=!(end13&(1U<<6)),protected=!!(original&0x4000U);
    if (protected) {
        /* CCMP128 is the data cipher supported by the reused station
         * layer. Never mark an unverified/unsupported cipher decrypted. */
        unsigned errors=(1U<<12)|(1U<<15)|(3U<<16)|(1U<<22)|(0x3fU<<26);
        if (!info.decrypted || ((end14>>10)&7U) || (end13&errors) ||
            !(mpdu4&(1U<<9)) || ((mpdu2>>2)&15U)!=6)
            return -EBADMSG;
    }
    size_t total=length+(qos?2:0)+(protected?16:0)+4;
    if (capacity<total) return -ENOSPC;
    uint8_t *out=output;memcpy(out,body,header);
    fc=(fc&~0xc080U)|(qos?0x80U:0)|(protected?0x4000U:0);put16(out,fc);
    size_t position=header;
    if (qos) {put16(out+position,info.tid);position+=2;}
    if (protected) {
        unsigned pn0=get32(&desc.mpdu_start.pn[0]),pn1=get32(&desc.mpdu_start.pn[1]);
        unsigned key=get32(&desc.mpdu_start.info5)&3U;
        out[position]=pn0;out[position+1]=pn0>>8;out[position+2]=0;out[position+3]=0x20|(key<<6);
        out[position+4]=pn0>>16;out[position+5]=pn0>>24;out[position+6]=pn1;out[position+7]=pn1>>8;
        position+=8;
    }
    memcpy(out+position,body+header,length-header);position+=length-header;
    if (protected) {memset(out+position,0,8);position+=8;} /* MIC verified by hardware */
    memset(out+position,0,4); /* FCS verified and stripped by hardware */
    *decrypted=protected;
    return total;
}

int wcn_frame_rx_mpdu(struct wcn_rx_aggregate rings[A20_WCN_RX_RING_COUNT],
                      uint32_t sequence, uint32_t epoch,
                      const struct a20_wcn_rx *input, size_t bytes,
                      void *scratch, size_t capacity, const uint8_t **frame, bool *decrypted)
{
    if (bytes < sizeof(*input))
        return -EPROTO;
    unsigned flags = input->flags;
    if (flags && (!(flags & A20_WCN_RX_VALID) || flags >= 64))
        return -EPROTO;
    unsigned ring = (flags >> A20_WCN_RX_RING_SHIFT) & (A20_WCN_RX_RING_COUNT-1);
    struct wcn_rx_aggregate *aggregate = &rings[ring];
    unsigned boundary = flags & (A20_WCN_RX_FIRST | A20_WCN_RX_LAST);
    bool first = boundary == A20_WCN_RX_FIRST;
    bool last = boundary == A20_WCN_RX_LAST;
    if (!flags || boundary == (A20_WCN_RX_FIRST | A20_WCN_RX_LAST)) {
        aggregate->body_bytes = 0;
        *frame = scratch;
        return wcn_frame_receive(scratch, capacity, input, bytes, decrypted);
    }

    size_t previous = aggregate->body_bytes;
    aggregate->body_bytes = 0;
    if (!first && (!previous || aggregate->sequence+1 != sequence || aggregate->epoch != epoch ||
                   aggregate->peer != le16toh(input->peer) || aggregate->frequency != le16toh(input->frequency)))
        return -EPROTO;

    int length = wcn_frame_receive(scratch, capacity, input, bytes, decrypted);
    if (length < 0)
        return length;
    const uint8_t *subframe = scratch;
    const uint8_t *mpdu = input->packet + offsetof(struct wcn_hal_rx_desc_wcn7850, mpdu_start);
#define MPDU(field) (mpdu + offsetof(struct wcn_rx_mpdu_start_qcn9274, field))
    unsigned sequence_control = get16(MPDU(seq_ctrl));
    unsigned fc = get16(subframe);
    if ((fc & 0x07fcU) != 0x0288U || (get32(MPDU(info4)) & 0x4cU) != 0x4cU ||
        (sequence_control & 15U) || (MPDU(addr1)[0] & 1U) ||
        memcmp(MPDU(addr2), subframe+10, 6) || (subframe[16] & 1U))
        return -EPROTO;
    if (!(subframe[4] & 1U) && memcmp(MPDU(addr1), subframe+4, 6))
        return -EPROTO;

    size_t prefix = *decrypted ? 34 : 26;
    size_t trailer = *decrypted ? 12 : 4;
    if ((size_t)length <= prefix+trailer)
        return -EPROTO;
    size_t payload = length-prefix-trailer;
    uint8_t *out = aggregate->frame;
    if (first) {
        memcpy(out, subframe, prefix);
        memcpy(out+4, MPDU(addr1), 6);
        put16(out+22, sequence_control);
        out[24] |= 0x80; /* A-MSDU present. */
        aggregate->prefix = prefix;
        aggregate->epoch = epoch;
        aggregate->peer = le16toh(input->peer);
        aggregate->frequency = le16toh(input->frequency);
        previous = 0;
    } else if (aggregate->prefix != prefix || get16(out) != fc ||
               get16(out+22) != sequence_control || (out[24] & 15U) != input->tid ||
               memcmp(out+4, MPDU(addr1), 12) ||
               (*decrypted && memcmp(out+26, subframe+26, 8))) {
        return -EPROTO;
    }
#undef MPDU

    size_t aligned = (previous+3U)&~3U;
    size_t total = aligned+14+payload;
    if (total > WCN_AMSDU_MAX_BYTES)
        return -EMSGSIZE;
    uint8_t *body = out+prefix;
    memset(body+previous, 0, aligned-previous);
    memcpy(body+aligned, subframe+4, 6);
    memcpy(body+aligned+6, subframe+16, 6);
    body[aligned+12] = payload >> 8;
    body[aligned+13] = payload;
    memcpy(body+aligned+14, subframe+prefix, payload);
    aggregate->sequence = sequence;
    if (!last) {
        aggregate->body_bytes = total;
        return 0;
    }
    memset(body+total, 0, trailer);
    *frame = out;
    return prefix+total+trailer;
}

int wcn_frame_transmit(void *output,size_t capacity,const void *frame,size_t length)
{
    if (!output || !frame || length<24) return -EINVAL;
    unsigned fc=get16(frame);
    if ((fc&0xcU)!=8 || (fc&3U) || (fc&0x8000U)) return -EOPNOTSUPP;
    unsigned header=(fc&0x300U)==0x300U?30:24;
    bool qos=!!(fc&0x80U);
    if (length<header+(qos?2:0)) return -EPROTO;
    if (capacity<length-(qos?2:0)) return -ENOSPC;
    /* Copy header before the body so an in-place conversion is safe. */
    memmove(output,frame,header);
    memmove((uint8_t *)output+header,(const uint8_t *)frame+header+(qos?2:0),length-header-(qos?2:0));
    put16(output,fc&~0x80U);
    return length-(qos?2:0);
}

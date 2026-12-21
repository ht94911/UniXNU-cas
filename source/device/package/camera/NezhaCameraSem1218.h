/* SPDX-License-Identifier: MIT */
#ifndef NEZHA_CAMERA_SEM1218_H
#define NEZHA_CAMERA_SEM1218_H
#include "NezhaCameraCci.h"
#include "NezhaCameraAuxProfile.h"

/* SEMCO tele actuator on CCI0 master 0. Only the calibrated AF interval
 * is exposed as a logical 12-bit range. Never issue OIS commands or
 * change the independently controlled zoom axis. */
struct NzSemAf {
    uint16_t inf,macro,position;
    bool awake,ready;
};
enum { NzSemSlave=0x59, NzSemLogicalMax=2048 };
static inline uint16_t nz_sem_code(const struct NzSemAf *a,unsigned pos)
{
    return (uint16_t)(a->inf+(((unsigned)a->macro-a->inf)*pos+NzSemLogicalMax/2)/NzSemLogicalMax);
}
static inline bool nz_sem_byte(const struct NezhaCameraRegisterIo *io,uint16_t reg,uint8_t value,
    struct NezhaCameraCciObservation *o)
{
    return nezha_camera_cci_write_byte(io,0,NzSemSlave,reg,value,o)==NezhaCciOk;
}
static inline bool nz_sem_move(const struct NezhaCameraRegisterIo *io,struct NzSemAf *a,
    unsigned pos,struct NezhaCameraCciObservation *o)
{
    if (!a || !io || !io->wait_ms || !a->awake || !o || pos>NzSemLogicalMax ||
        a->inf<3920 || a->macro>29598 || a->macro<=a->inf) return false;
    uint16_t dac=nz_sem_code(a,pos);
    /* CamX move for the fixed factory AF calibration point (3.075).
     * The four-byte 0x250 value and two-byte 0x254 code are each
     * little endian on the wire. This is the optical axis reference,
     * independent of the UI label and digital crop. Keep it fixed. */
    static const uint8_t ratio[4]={0xcd,0xcc,0x44,0x40};
    uint8_t data[2]={0};
    uint16_t wire=(uint16_t)((dac<<8)|(dac>>8));
    if (!nz_sem_byte(io,0x256,0,o) ||
        nezha_camera_cci_write_burst(io,0,NzSemSlave,0x250,ratio,sizeof(ratio),
            NezhaCameraCciCanoeQueue0Words,o)!=NezhaCciOk ||
        nezha_camera_cci_write_word(io,0,NzSemSlave,0x254,wire,o)!=NezhaCciOk ||
        !nz_sem_byte(io,0x256,1,o)) return false;
    io->wait_ms(io->context,5);
    if (nezha_camera_cci_read(io,0,NzSemSlave,0x254,data,2,o)!=NezhaCciOk ||
        ((unsigned)data[0]|((unsigned)data[1]<<8))!=dac) return false;
    a->position=(uint16_t)pos;
    return true;
}
static inline bool nz_sem_start(const struct NezhaCameraRegisterIo *io,struct NzSemAf *a,
    const struct NzAuxProfile *aux,struct NezhaCameraCciObservation *o)
{
    if (!a || !io || !io->wait_ms || !aux || !o || aux->lens!=NzTele || aux->variant!=2 ||
        !aux->infinity || !aux->macro || a->awake ||
        aux->infinity<3920 || aux->macro>29598 || aux->infinity>=aux->macro) return false;
    uint8_t status=0;
    if (nezha_camera_cci_read_byte(io,0,NzSemSlave,0x208,&status,o)!=NezhaCciOk ||
        status==0xff) return false;
    a->inf=aux->infinity; a->macro=aux->macro;
    /* 176 only ran the actuator initialization; a matching target
     * register does not mean the motor is out of standby. Replay the
     * paired 36686 active sequence and require the mode bit to stick. */
    if (!nz_sem_byte(io,0x200,1,o)) return false;
    a->awake=true;
    io->wait_ms(io->context,1);
    if (!nz_sem_byte(io,0x202,10,o)) return false;
    io->wait_ms(io->context,1);
    uint8_t mode=0;
    if (nezha_camera_cci_read_byte(io,0,NzSemSlave,0x200,&mode,o)!=NezhaCciOk ||
        mode!=1) return false;
    io->wait_ms(io->context,1);
    if (!nz_sem_move(io,a,0,o)) return false;
    a->ready=true;
    return true;
}
static inline bool nz_sem_stop(const struct NezhaCameraRegisterIo *io,struct NzSemAf *a,
    struct NezhaCameraCciObservation *o)
{
    if (!a || !io || !io->wait_ms || !o) return false;
    if (!a->awake) return true;
    while (a->ready && a->position) {
        if (!nz_sem_move(io,a,a->position>256?a->position-256:0,o)) {
            a->ready=false;
            if (o->needs_recovery) return false;
        }
    }
    if (!nz_sem_byte(io,0x200,0,o)) return false;
    io->wait_ms(io->context,2);
    a->ready=a->awake=false;
    return true;
}
#endif

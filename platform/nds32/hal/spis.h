#ifndef GP5_HAL_SPIS_H
#define GP5_HAL_SPIS_H
#include <stdint.h>
/* SPI slave of the BP1048 with its two DMA channels: the audio stream to and from the DSP, which is
 * the SPI master and starts one transfer per audio block. Our own driver; only what the GP-5 uses:
 * port 1 on A20..A23, clock mode 0, receive on DMA channel 4, send on DMA channel 5, block transfers. */
#define GP5_IRQ_SPIS_DMA 13                                  /* DMA channel 4 (receive) done */
void gp5_spis_init(void);                                    /* pins, slave, both DMA channels, flags cleared */
void gp5_spis_start(const void *tx, void *rx, uint32_t n);   /* arm one exchange of n bytes each way */
void gp5_spis_clear_flags(void);                             /* both channels' DMA flags, nothing else */
int  gp5_spis_done(void);                                    /* both channels finished: 1 (and the slave's DMA requests off) */
void gp5_spis_release(void);                 /* stop; pins A20..A23 back as they were */
void gp5_spis_rearm(const void *tx, void *rx, uint32_t n);   /* clear the flags and arm the next exchange */
int  gp5_spis_cs_idle(void);                                 /* 1 between exchanges (chip select high) */
/* (1.1, diagnostics) the slave's flags register as read (bit 3: receive overrun), each channel's status (bit 0 done,
 * bit 10 error) and the channel's length register, without changing anything */
uint32_t gp5_spis_flags(void);
uint32_t gp5_spis_ch_status(int tx);
/* (1.2 bench, the link sweep) the slave control register without its DMA request bits; set it, keeping them */
uint32_t gp5_spis_ctrl(void);
void gp5_spis_ctrl_set(uint32_t v);
/* pads A20..A23 at the stronger drive with their input enables on (1), or as they were (0); drive and enable
 * registers after, as read, in v[0..1] */
void gp5_spis_pads(int on, uint32_t *v);
/* both DMA channels in circular mode (receive threshold = one exchange of n bytes, interrupt on it), the transmit FIFO
 * holding tx before the next chip select; gp5_spis_init() takes it back to block mode */
void gp5_spis_circ_start(const void *tx, uint32_t n);
int  gp5_spis_circ_ready(uint32_t n);                        /* n received bytes waiting */
void gp5_spis_circ_take(void *rx, uint32_t n);               /* them, out of the FIFO */
void gp5_spis_circ_put(const void *tx, uint32_t n);          /* n more bytes into the transmit FIFO */
uint32_t gp5_spis_ch_reg(int tx, uint32_t off);              /* a channel register as read */
#endif

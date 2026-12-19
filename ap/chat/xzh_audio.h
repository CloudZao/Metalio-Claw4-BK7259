#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BH1098 I2S duplex (16 kHz, 32-bit slots). GPIO47 is never driven low. */
int xzh_audio_open(void);
/* Speaker only. Skips the mic ring. */
int xzh_audio_open_play(void);
void xzh_audio_close(void);
int xzh_audio_is_open(void);
void xzh_audio_pa(int on);
/* 0: listening — drop TX and force PA off so leftover TTS cannot
 * reopen P25. 1: speaking. */
void xzh_audio_allow_tx(int on);
/* 0..100. Scales samples in xzh_audio_write_pcm. Default 100. */
void xzh_audio_set_volume(int pct);
int xzh_audio_get_volume(void);
void xzh_audio_drain(void);
/* Move RX DMA pause forward and bk_i2s_start(). Safe if already open. */
void xzh_audio_rx_kick(void);
int xzh_audio_read_pcm(int16_t *pcm, int samples);
int xzh_audio_write_pcm(const int16_t *pcm, int samples);

#ifdef __cplusplus
}
#endif

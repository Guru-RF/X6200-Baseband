#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * CoFi-Lite core wrapper over TFLite Micro. The exported graph takes float32
 * front-end features and keeps its weights int8 and its activations int16. It
 * is stateless: every Run() returns the int16 recurrent caches, which must be
 * fed back into the next call; the wrapper owns those copies and does the
 * feedback itself.
 *
 * Init() returns 0 on success, negative on failure. Run() is not reentrant and
 * takes ERB/LFB features laid out as the graph expects.
 */
int      Sdr_Nn_Core_Init(void);
int      Sdr_Nn_Core_Run(const float *erb_feat, const float *lfb_feat,
                         float *de, float *df);
uint32_t Sdr_Nn_Core_Arena_Used(void);

#ifdef __cplusplus
}
#endif
#ifndef _MESH_KVM_AUDIO_WIN_H_
#define _MESH_KVM_AUDIO_WIN_H_

#include "kvm.h"

#ifdef __cplusplus
extern "C" {
#endif

void kvm_audio_start(ILibKVM_WriteHandler writeHandler, void *reserved);
void kvm_audio_stop(void);

#ifdef __cplusplus
}
#endif

#endif

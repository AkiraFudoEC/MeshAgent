#ifndef _MESH_KVM_AUDIO_WIN_H_
#define _MESH_KVM_AUDIO_WIN_H_

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*kvm_audio_write_fn)(char *buffer, int bufferLen, void *reserved);

void kvm_audio_start(kvm_audio_write_fn writeFn, void *reserved);
void kvm_audio_stop(void);

#ifdef __cplusplus
}
#endif

#endif

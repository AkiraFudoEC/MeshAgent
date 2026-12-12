#include "audio_win.h"

#ifdef _MESH_AUDIO_OPUS

#include <Windows.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <opus/opus.h>

#include "meshcore/meshdefines.h"

static const GUID MESH_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT = { 0x00000003, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };
static const GUID MESH_KSDATAFORMAT_SUBTYPE_PCM        = { 0x00000001, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71 } };

#define AUDIO_TARGET_RATE 48000
#define AUDIO_TARGET_CHANNELS 2
#define AUDIO_FRAME_SAMPLES 960
#define AUDIO_FRAME_FLOATS (AUDIO_FRAME_SAMPLES * AUDIO_TARGET_CHANNELS)
#define AUDIO_MAX_PACKET 1500

static volatile LONG g_audioSpin = 0;
static HANDLE g_audioThread = NULL;
static HANDLE g_audioStopEvent = NULL;
static kvm_audio_write_fn g_audioWriteFn = NULL;
static void *g_audioReserved = NULL;

static void audio_lock(void)
{
	while (InterlockedExchange(&g_audioSpin, 1) != 0) { Sleep(0); }
}

static void audio_unlock(void)
{
	InterlockedExchange(&g_audioSpin, 0);
}

static void audio_emit_opus_frame(OpusEncoder *enc, const float *pcm48)
{
	unsigned char pkt[8 + AUDIO_MAX_PACKET];
	int opusLen;
	unsigned short totalLen;
	kvm_audio_write_fn wf;
	void *res;

	opusLen = opus_encode_float(enc, pcm48, AUDIO_FRAME_SAMPLES, pkt + 8, AUDIO_MAX_PACKET);
	if (opusLen <= 0) return;

	totalLen = (unsigned short)(8 + opusLen);
	pkt[0] = (unsigned char)((MNG_KVM_AUDIO >> 8) & 0xFF);
	pkt[1] = (unsigned char)(MNG_KVM_AUDIO & 0xFF);
	pkt[2] = (unsigned char)((totalLen >> 8) & 0xFF);
	pkt[3] = (unsigned char)(totalLen & 0xFF);
	pkt[4] = 1; // codec: 1 = Opus
	pkt[5] = AUDIO_TARGET_CHANNELS;
	pkt[6] = (unsigned char)((480 >> 8) & 0xFF); // 480 * 100 = 48000 Hz
	pkt[7] = (unsigned char)(480 & 0xFF);

	audio_lock();
	wf = g_audioWriteFn;
	res = g_audioReserved;
	audio_unlock();

	if (wf != NULL)
	{
		wf((char *)pkt, (int)totalLen, res);
	}
}

static void audio_read_sample_lr(const unsigned char *frame, int channels, int bitsPerSample, int isFloat, float *outL, float *outR)
{
	float l = 0.0f, r = 0.0f;
	if (isFloat && bitsPerSample == 32)
	{
		const float *f = (const float *)frame;
		l = f[0];
		r = (channels > 1) ? f[1] : l;
	}
	else if (!isFloat && bitsPerSample == 16)
	{
		const int16_t *s = (const int16_t *)frame;
		l = (float)s[0] / 32768.0f;
		r = (channels > 1) ? ((float)s[1] / 32768.0f) : l;
	}
	else if (!isFloat && bitsPerSample == 24)
	{
		uint32_t u0 = (uint32_t)frame[0] | ((uint32_t)frame[1] << 8) | ((uint32_t)frame[2] << 16) | ((frame[2] & 0x80) ? 0xFF000000u : 0u);
		l = (float)((int32_t)u0) / 8388608.0f;
		if (channels > 1)
		{
			uint32_t u1 = (uint32_t)frame[3] | ((uint32_t)frame[4] << 8) | ((uint32_t)frame[5] << 16) | ((frame[5] & 0x80) ? 0xFF000000u : 0u);
			r = (float)((int32_t)u1) / 8388608.0f;
		}
		else
		{
			r = l;
		}
	}
	else if (!isFloat && bitsPerSample == 32)
	{
		const int32_t *s = (const int32_t *)frame;
		l = (float)((double)s[0] / 2147483648.0);
		r = (channels > 1) ? (float)((double)s[1] / 2147483648.0) : l;
	}
	if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
	if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
	*outL = l;
	*outR = r;
}

static DWORD WINAPI audio_capture_thread(LPVOID param)
{
	HRESULT hrCo;
	int err = 0;
	OpusEncoder *enc;
	float pcm48[AUDIO_FRAME_FLOATS];
	int pcmCount = 0;
	int silentPackets = 0;
	HANDLE stopEvent = (HANDLE)param;

	if (stopEvent == NULL) return 0;

	hrCo = CoInitializeEx(NULL, COINIT_MULTITHREADED);
	enc = opus_encoder_create(AUDIO_TARGET_RATE, AUDIO_TARGET_CHANNELS, OPUS_APPLICATION_AUDIO, &err);
	if (enc == NULL || err != OPUS_OK)
	{
		if (enc != NULL) opus_encoder_destroy(enc);
		if (SUCCEEDED(hrCo)) CoUninitialize();
		return 0;
	}
	opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
	opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));
	opus_encoder_ctl(enc, OPUS_SET_VBR(1));

	while (WaitForSingleObject(stopEvent, 0) == WAIT_TIMEOUT)
	{
		IMMDeviceEnumerator *pEnum = NULL;
		IMMDevice *pDev = NULL;
		IAudioClient *pClient = NULL;
		IAudioCaptureClient *pCapture = NULL;
		WAVEFORMATEX *pwfx = NULL;
		HRESULT hr;
		int isFloat = 0, bits = 0, srcCh = 0, blockAlign = 0;
		DWORD srcRate = AUDIO_TARGET_RATE;
		double step = 1.0, phase = 0.0;
		float prevL = 0.0f, prevR = 0.0f;

		hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void **)&pEnum);
		if (FAILED(hr) || pEnum == NULL) goto cleanup_device;

		hr = pEnum->GetDefaultAudioEndpoint(eRender, eConsole, &pDev);
		if (FAILED(hr) || pDev == NULL) goto cleanup_device;

		hr = pDev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, (void **)&pClient);
		if (FAILED(hr) || pClient == NULL) goto cleanup_device;

		hr = pClient->GetMixFormat(&pwfx);
		if (FAILED(hr) || pwfx == NULL) goto cleanup_device;

		srcCh = (int)pwfx->nChannels;
		srcRate = pwfx->nSamplesPerSec;
		bits = (int)pwfx->wBitsPerSample;
		blockAlign = (int)pwfx->nBlockAlign;
		if (pwfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
		{
			isFloat = 1;
		}
		else if (pwfx->wFormatTag == WAVE_FORMAT_PCM)
		{
			isFloat = 0;
		}
		else if (pwfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && pwfx->cbSize >= 22)
		{
			const WAVEFORMATEXTENSIBLE *ex = (const WAVEFORMATEXTENSIBLE *)pwfx;
			if (memcmp(&ex->SubFormat, &MESH_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT, sizeof(GUID)) == 0) isFloat = 1;
			else if (memcmp(&ex->SubFormat, &MESH_KSDATAFORMAT_SUBTYPE_PCM, sizeof(GUID)) == 0) isFloat = 0;
			else goto cleanup_device;
		}
		else
		{
			goto cleanup_device;
		}

		if (srcCh <= 0 || srcRate == 0 || blockAlign <= 0 || !((isFloat && bits == 32) || (!isFloat && (bits == 16 || bits == 24 || bits == 32))))
		{
			goto cleanup_device;
		}

		step = (double)srcRate / (double)AUDIO_TARGET_RATE;

		hr = pClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 2000000, 0, pwfx, NULL);
		if (FAILED(hr)) goto cleanup_device;

		hr = pClient->GetService(__uuidof(IAudioCaptureClient), (void **)&pCapture);
		if (FAILED(hr) || pCapture == NULL) goto cleanup_device;

		hr = pClient->Start();
		if (FAILED(hr)) goto cleanup_device;

		while (WaitForSingleObject(stopEvent, 5) == WAIT_TIMEOUT)
		{
			UINT32 pktFrames = 0;
			hr = pCapture->GetNextPacketSize(&pktFrames);
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) break;

			while (pktFrames > 0)
			{
				BYTE *pData = NULL;
				UINT32 numFrames = 0;
				DWORD flags = 0;
				hr = pCapture->GetBuffer(&pData, &numFrames, &flags, NULL, NULL);
				if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr))
				{
					pktFrames = 0;
					break;
				}

				if (flags & AUDCLNT_BUFFERFLAGS_SILENT)
				{
					silentPackets++;
					if (silentPackets <= 5)
					{
						UINT32 f;
						UINT32 outFrames = (srcRate == AUDIO_TARGET_RATE) ? numFrames : (UINT32)(((double)numFrames / step) + 1.0);
						for (f = 0; f < outFrames; ++f)
						{
							pcm48[pcmCount * 2] = 0.0f;
							pcm48[pcmCount * 2 + 1] = 0.0f;
							pcmCount++;
							if (pcmCount == AUDIO_FRAME_SAMPLES)
							{
								audio_emit_opus_frame(enc, pcm48);
								pcmCount = 0;
							}
						}
					}
					else
					{
						pcmCount = 0;
					}
					prevL = 0.0f;
					prevR = 0.0f;
					phase = 0.0;
				}
				else if (pData != NULL && numFrames > 0)
				{
					silentPackets = 0;
					if (srcRate == AUDIO_TARGET_RATE)
					{
						UINT32 f;
						for (f = 0; f < numFrames; ++f)
						{
							float l, r;
							audio_read_sample_lr(pData + (size_t)f * (size_t)blockAlign, srcCh, bits, isFloat, &l, &r);
							pcm48[pcmCount * 2] = l;
							pcm48[pcmCount * 2 + 1] = r;
							pcmCount++;
							if (pcmCount == AUDIO_FRAME_SAMPLES)
							{
								audio_emit_opus_frame(enc, pcm48);
								pcmCount = 0;
							}
						}
					}
					else
					{
						while (phase < (double)numFrames - 1.0)
						{
							float l0, r0, l1, r1;
							double frac;
							if (phase < 0.0)
							{
								frac = phase + 1.0;
								l0 = prevL; r0 = prevR;
								audio_read_sample_lr(pData, srcCh, bits, isFloat, &l1, &r1);
							}
							else
							{
								UINT32 idx = (UINT32)phase;
								frac = phase - (double)idx;
								audio_read_sample_lr(pData + (size_t)idx * (size_t)blockAlign, srcCh, bits, isFloat, &l0, &r0);
								audio_read_sample_lr(pData + (size_t)(idx + 1) * (size_t)blockAlign, srcCh, bits, isFloat, &l1, &r1);
							}
							pcm48[pcmCount * 2] = (float)(l0 + (l1 - l0) * frac);
							pcm48[pcmCount * 2 + 1] = (float)(r0 + (r1 - r0) * frac);
							pcmCount++;
							if (pcmCount == AUDIO_FRAME_SAMPLES)
							{
								audio_emit_opus_frame(enc, pcm48);
								pcmCount = 0;
							}
							phase += step;
						}
						phase -= (double)numFrames;
						audio_read_sample_lr(pData + (size_t)(numFrames - 1) * (size_t)blockAlign, srcCh, bits, isFloat, &prevL, &prevR);
					}
				}

				pCapture->ReleaseBuffer(numFrames);
				hr = pCapture->GetNextPacketSize(&pktFrames);
				if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) break;
			}
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED || FAILED(hr)) break;
		}

		pClient->Stop();

cleanup_device:
		if (pwfx != NULL) { CoTaskMemFree(pwfx); pwfx = NULL; }
		if (pCapture != NULL) { pCapture->Release(); pCapture = NULL; }
		if (pClient != NULL) { pClient->Release(); pClient = NULL; }
		if (pDev != NULL) { pDev->Release(); pDev = NULL; }
		if (pEnum != NULL) { pEnum->Release(); pEnum = NULL; }

		if (WaitForSingleObject(stopEvent, 200) != WAIT_TIMEOUT) break;
	}

	opus_encoder_destroy(enc);
	if (SUCCEEDED(hrCo)) CoUninitialize();
	return 0;
}

extern "C" void kvm_audio_start(kvm_audio_write_fn writeFn, void *reserved)
{
	if (writeFn == NULL) return;
	audio_lock();
	g_audioWriteFn = writeFn;
	g_audioReserved = reserved;
	if (g_audioThread != NULL)
	{
		if (WaitForSingleObject(g_audioThread, 0) == WAIT_TIMEOUT)
		{
			audio_unlock();
			return;
		}
		CloseHandle(g_audioThread);
		g_audioThread = NULL;
	}
	if (g_audioStopEvent != NULL)
	{
		CloseHandle(g_audioStopEvent);
		g_audioStopEvent = NULL;
	}
	g_audioStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (g_audioStopEvent != NULL)
	{
		g_audioThread = CreateThread(NULL, 0, audio_capture_thread, g_audioStopEvent, 0, NULL);
		if (g_audioThread == NULL)
		{
			CloseHandle(g_audioStopEvent);
			g_audioStopEvent = NULL;
		}
	}
	audio_unlock();
}

extern "C" void kvm_audio_stop(void)
{
	HANDLE hThread = NULL;
	HANDLE hEvent = NULL;
	DWORD waitRes = WAIT_OBJECT_0;

	audio_lock();
	g_audioWriteFn = NULL;
	g_audioReserved = NULL;
	hThread = g_audioThread;
	hEvent = g_audioStopEvent;
	g_audioThread = NULL;
	g_audioStopEvent = NULL;
	if (hEvent != NULL) SetEvent(hEvent);
	audio_unlock();

	if (hThread != NULL)
	{
		waitRes = WaitForSingleObject(hThread, 3000);
		CloseHandle(hThread);
	}
	if (hEvent != NULL && waitRes == WAIT_OBJECT_0)
	{
		CloseHandle(hEvent);
	}
}

#else

extern "C" void kvm_audio_start(kvm_audio_write_fn writeFn, void *reserved)
{
	(void)writeFn;
	(void)reserved;
}

extern "C" void kvm_audio_stop(void)
{
}

#endif

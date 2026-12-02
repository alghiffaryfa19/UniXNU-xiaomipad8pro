/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ADSP hardware Fluence on the capture path (mic-ns1, piano-audio-mic-ns=1, docs/drivers/audio.md section 17): the stock
 * Fluence Endfire TX device-pp subgraph 0xb000003c (NS module 0x07001033; graph keys {DEVICETX handset-mic 0xA3000004,
 * STREAMTX PCM record 0xB1000001, INSTANCE 1, DEVICEPP_TX Endfire 0xAD000003} — the DMIC0+DMIC2 record pair), opened by
 * PianoAudio between its mic device graph 0x4008 and its capture stream graph 0x4003, instead of the direct
 * AR_IID_MIC_LOG -> AR_IID_CAP_LOG link (PianoAudioReach.h):
 *   mic device subgraph 0x4008:      [codec DMA source 0x6080 (VA TX0)] -> [LOG 0x6081] -+
 *                                                                                         | (cross-graph, this open)
 *   device-pp subgraph 0xb000003c, one container 0xe0000048, fourteen modules (the stock ACDB's graph data, below):
 *     [MFC 0x417a] -> [HPF 0x43e9] -> [GAIN 0x43e7] -> [HPF 0x43ea] -> [mux 0x417c:2]; [mux:1] -> [LOG 0x417d] -> [NS 0x4180:2],
 *     [mux:3] -> [LOG 0x417e] -> [NS:4] (the two-mic reference pair); [NS] -> [HPF 0x43eb] -> [WNR 0x43e8] -> [AGC 0x43ec] ->
 *     [LOG 0x417f] -> [SPLITTER 0x46fb] -+ (cross-graph, this open)
 *     [MFC 0x417b] (the echo reference; unconnected: record NS, no hardware EC) -> [mux:4]
 *   capture stream subgraph 0x4003:  [LOG 0x6020] -> [MFC 0x6021] -> [PCM CNV 0x6022] -> [PCM ENC 0x6023] -> [RD_SH 0x6024]
 * The tuning is not here: every ACDB parameter of the subgraph's default calibration comes at run time from the owner's own
 * ACDB through tooling/audio/mic-ns-extract.py (the private file PianoAudio/mic-ns.bin, below), like speaker protection's
 * (AudioSpkProt.h). The models (the NS's parameters 0x800106f 2956 B and 0x8001071 4096 B) ride in the mapped parameter area
 * (out of band, as MIPLAY's 6180-byte configuration does); the small tuning parameters go in band, packed into SET_CFGs
 * (spk_set_entries, reused). After them the driver sends its own: the input MFC 0x417a's output media format (the VA
 * DMIC0+DMIC2 capture: 48 kHz / 16 bit / 2 ch, FL FR), which the ACDB holds only as a placeholder. The out-of-band payloads stage in
 * the slice's mic-ns area AUDIO_DMA_MIC_NS_PARAM (AudioSession.h) — the speaker protection's AUDIO_DMA_PARAM is never touched, so a
 * speaker start and a Mic start in the same tick cannot overwrite each other's pending payloads.
 * The echo-ref MFC 0x417b's input is left unconnected (its ACDB calibration runs muted): record noise suppression, no hardware
 * echo cancellation (the macOS side's VPIO substitutes, as without the device-pp).
 * Boot arg piano-audio-mic-ns (machdep.piano_audio_mic_ns), default 0 = off = the capture plan exactly as without this module
 * (the same static ar_mic_live_steps, byte for byte; the rollback). =1 with a valid mic-ns.bin opens the device-pp subgraph
 * between the mic device and the capture stream: mapped slice (periods, parameter area, capture periods in one map), open mic
 * device .. its logger .. open device-pp (out of band) .. its parameters .. the MFC's format .. open capture stream (its open
 * payload carries no MIC_LOG link: the SPLITTER 0x46fb feeds its LOG 0x6020) .. prepare mic, prepare device-pp, prepare capture
 * .. the VA macro's DMIC route .. start mic, start device-pp, start capture; undone in reverse (the device-pp stopped between
 * the stream and the device). At the first ADSP refusal the plan is undone exactly and the Mic retries on the direct
 * passthrough plan (the Mic never stays dead: fallback for the rest of the boot, a new machdep request clears it).
 * Portable C, new code for PianoAudio (layouts: the AudioReach APM API and the stock ACDB's graph data, read as
 * specifications). No I/O. */
#ifndef PIANO_AUDIO_MIC_NS_H
#define PIANO_AUDIO_MIC_NS_H
#include <stdint.h>
#include "AudioSequence.h"
#include "AudioSpkProt.h"
#ifdef __cplusplus
extern "C" {
#endif

#define MIC_NS_SG 0xb000003cu
#define MIC_NS_CONT 0xe0000048u
#define MIC_NS_MOD_MFC 0x07001015u
#define MIC_NS_MOD_MUX 0x07001028u         /* the mic/echo-ref aggregator */
#define MIC_NS_MOD_LOG 0x0700101Au
#define MIC_NS_MOD_NS 0x07001033u          /* Fluence Endfire */
#define MIC_NS_MOD_GAIN 0x07001002u
#define MIC_NS_MOD_WNR 0x07001068u
#define MIC_NS_MOD_HPF 0x07001014u
#define MIC_NS_MOD_AGC 0x07001017u
#define MIC_NS_MOD_SPLITTER 0x07001011u
#define MIC_NS_IID_MFC_IN 0x417au
#define MIC_NS_IID_MFC_ECHO 0x417bu
#define MIC_NS_IID_MUX 0x417cu
#define MIC_NS_IID_LOG_A 0x417du
#define MIC_NS_IID_LOG_B 0x417eu
#define MIC_NS_IID_LOG_C 0x417fu
#define MIC_NS_IID_NS 0x4180u
#define MIC_NS_IID_GAIN 0x43e7u
#define MIC_NS_IID_WNR 0x43e8u
#define MIC_NS_IID_HPF_A 0x43e9u
#define MIC_NS_IID_HPF_B 0x43eau
#define MIC_NS_IID_HPF_C 0x43ebu
#define MIC_NS_IID_AGC 0x43ecu
#define MIC_NS_IID_SPLIT 0x46fbu
#define MIC_NS_PID_MFC_OUTPUT 0x08001024u  /* the driver's own (the ACDB's placeholder is refused) */
#define MIC_NS_PID_PERSISTENT 0x80011d8u   /* in the ACDB's PPTC: the DSP serves it itself, a file carrying it is refused */

#define MIC_NS_MAGIC 0x534e4d50u           /* "PMNS" */
#define MIC_NS_VERSION 1u
#define MIC_NS_MAX_ENTRIES SPK_MAX_ENTRIES
#define MIC_NS_MAX_PARAM SPK_MAX_PARAM

typedef struct {
    SpkParam e[MIC_NS_MAX_ENTRIES];
    unsigned count;
    uint32_t bytes;
    int have;
} MicNs;
/* 0, or -1 with *why (a static string): the file as above. */
int mic_ns_parse(MicNs *m, const uint8_t *file, uint32_t bytes, const char **why);
/* 1 for one of the Endfire device-pp subgraph's fourteen instances. */
int mic_ns_iid(uint32_t iid);

/* GRAPH_OPEN's payload (the parameter blocks only, as it goes out of band) into buf: the subgraph, its container (the stock
 * ACDB's properties, including the two unnamed subgraph ones), the fourteen modules with their ports and the sixteen links
 * (the subgraph's fourteen, then our mic LOG 0x6081:1 -> MFC 0x417a:2 and SPLITTER 0x46fb:1 -> capture LOG 0x6020:2). */
uint32_t mic_ns_open_payload(uint8_t *buf, uint32_t cap);
/* The driver's own configuration, one SET_CFG: the input MFC 0x417a's output media format (f: 48000, 16, 2) and channel map. */
uint32_t mic_ns_mfc_config(uint8_t *out, uint32_t cap, uint32_t port, uint32_t token, const ArFormat *f);

/* ---- the capture plan with the device-pp chain (AudioLive.c's mic_begin runs it as the capture plan's steps) */
#define MIC_NS_MAX_CHUNKS 16u
#define MIC_NS_MAX_STEPS 40u
typedef struct {
    ArMicPlan mic;                      /* ar_mic_defaults + the caller's geometry, owner and VA path (first: the sequence's
                                         * context casts to ArMicPlan, which the reused builders of AudioSequence.c read) */
    uint64_t dma_phys;                  /* the audio slice's physical base (the mic buffer's minus AUDIO_DMA_MIC) */
    uint32_t dma_bytes;                 /* AUDIO_DMA_BYTES: one map covers the periods, the parameter area and the capture
                                         * periods (the sequence has one map handle, the capture pump's) */
    const MicNs *ns;                    /* the parsed private file */
    uint32_t open_offset, open_bytes;   /* the device-pp GRAPH_OPEN payload in the parameter area */
    uint8_t order[MIC_NS_MAX_ENTRIES];
    SpkChunk chunk[MIC_NS_MAX_CHUNKS];
    int8_t step_chunk[MIC_NS_MAX_STEPS];
    unsigned chunks, oob_chunks, staged;
    ArStep steps[MIC_NS_MAX_STEPS];
    unsigned step_count;
} MicNsPlan;
/* The steps and the out-of-band payloads (area: the parameter area as the CPU sees it, area_bytes long; the owner publishes it
 * before the plan runs). p->mic must be filled first (ar_mic_defaults and the buffer, owner, va path), dma_phys/dma_bytes and
 * ns with it. 0, or -1 with *why. */
int ar_mic_ns_plan_init(MicNsPlan *p, uint8_t *area, uint32_t area_bytes, const char **why);
/* The DSP address of the parameter area's byte at offset (like spk_plan_address). */
uint64_t ar_mic_ns_address(const MicNsPlan *p, uint32_t offset);
/* The plan without the prefix a duplex-hold plan holds (ar_va_hold_steps' mask; 0: all of it). Null and 0 steps for another. */
const ArStep *ar_mic_ns_steps_held(MicNsPlan *p, unsigned mask, unsigned *count);

/* mic-ns1's larger state (the parsed private file and this start's plan with its steps): the owner's allocation, kept for the
 * boot (AudioLiveSpk is at the kernel's 16 KiB typed-allocation limit already). */
typedef struct {
    MicNs ns;
    MicNsPlan nsplan;                    /* built at each Mic start that runs the device-pp */
} MicNsState;

#ifdef __cplusplus
}
#endif
#endif

#include "core/RADEV2Engine.h"

#ifdef AETHER_ENABLE_RADE_V2

#include <algorithm>
#include <cmath>
#include <cstring>

#include <QLoggingCategory>

#include "core/RadeV2Tap.h"

#include "core/Resampler.h"

#ifdef HAVE_RADE_V2
extern "C" {
#include "rade_api.h"
// Speech <-> features goes through rade_c's own public header, added in API
// 2.5, rather than reaching into the private copy of Opus that librade builds
// its vocoders from. lpcnet.h and fargan.h are Opus DNN internals: nothing
// upstream promises they keep their shape, and rade_c v2.0.0 made the point by
// putting the vocoder state behind opaque handles for exactly this reason.
#include "rade_speech.h"
}
// Already declares extern "C" itself, so it must NOT be nested in the block
// above — upstream wrote it for C++ callers.
#include "rade_text.h"
#endif

// Declared by the ulog shim in third_party/radae_v2_text/util/logging/ulog.h,
// and defined here so every RADE V2 category is registered in one place.
//
// GLOBAL scope on purpose: the vendored rade_text.cpp is upstream code at
// global scope, so its qCDebug() resolves ::lcRadeV2Text(). Defining this
// inside namespace AetherSDR compiles here and then fails at link with
// 'undefined reference to lcRadeV2Text()' from rade_text.cpp.obj. Our own
// uses inside the namespace still find it by ordinary lookup.
Q_LOGGING_CATEGORY(lcRadeV2Text, "aether.radev2.text")

namespace AetherSDR {

Q_LOGGING_CATEGORY(lcRadeV2Codec, "aether.radev2.codec")

// Symbol-timing telemetry. A SEPARATE category on purpose, not folded into
// "aether.flex.waveform.rx": that one carries the per-packet VITA sequence check, which
// on a reordering path emitted ~70 lines a SECOND (479 in a 7 s burst on
// 2026-11-04). Anyone enabling timing telemetry for a QSO needs it to still be
// readable afterwards, so the high-rate data plane and the event-rate timing
// stream get their own switches.
Q_LOGGING_CATEGORY(lcRadeV2Timing, "aether.radev2.timing")

#ifdef HAVE_RADE_V2

namespace {

// V2's flag set. RADE_MODE_V2 (0x10) selects the V2 encoder/decoder inside the
// unified library; without it the same call opens a V1 codec that links, runs,
// and interoperates with nobody.
constexpr int kOpenFlags = RADE_USE_C_ENCODER | RADE_USE_C_DECODER
                         | RADE_MODE_V2 | RADE_VERBOSE_0;

// One analysis frame: 36 floats describing 10 ms of 16 kHz speech.
// rade_n_features_in_out() is 144 for V2 — four of these, ≈40 ms per step.
// rade_speech.c carries a #if that fails the build if this ever stops matching
// Opus's NB_TOTAL_FEATURES, so the two cannot drift apart silently.
constexpr int kFeaturesPerFrame = RADE_SPEECH_NB_FEATURES;

int msAt24k(int samples) { return samples * 1000 / RADEV2Engine::kWaveformRateHz; }

// rade_mistune() is a THREE-state indicator and its zero is overloaded: 0 means
// "no signal, OR in sync, OR not enough evidence yet" (rade_api.h:196-203), not
// "correctly tuned". Spelling the states out in the log keeps that ambiguity
// visible instead of printing a bare 0 that reads like a measurement.
//
// Scope, because it is narrower than it first appears: V2's CP autocorrelation
// acquires only within +/-31.25 Hz, and this reports a DIRECTION only while an
// offset between roughly 31.25 and 94 Hz is holding sync off. Once the receiver
// syncs it returns 0 — so it CANNOT confirm or refute a sync achieved one
// carrier away on an aliased estimate, which is the wrong-carrier hypothesis.
// It answers a different, still useful question: when sync drops out mid-over,
// was the signal simply mistuned at that moment?
const char* mistuneLabel(int m) {
    if (m > 0) return "HIGH(>31Hz)";
    if (m < 0) return "LOW(<-31Hz)";
    return "-";
}

}  // namespace

RADEV2Engine::RADEV2Engine(QObject* parent) : QObject(parent) {}

RADEV2Engine::~RADEV2Engine() { stop(); }

bool RADEV2Engine::start() {
    if (m_rade) return true;

    rade_initialize();

    // `model_file` is ignored in V2 — the weights are compiled in from
    // rade_enc_v2_data.c / rade_dec_v2_data.c. Passing a path that does not
    // exist is correct, not an oversight.
    m_rade = rade_open(const_cast<char*>("dummy"), kOpenFlags);
    if (!m_rade) {
        qCWarning(lcRadeV2Codec) << "rade_open() failed for RADE_MODE_V2";
        rade_finalize();
        return false;
    }

    m_speechEnc = rade_speech_enc_open();
    if (!m_speechEnc) {
        qCWarning(lcRadeV2Codec) << "rade_speech_enc_open() failed";
        rade_close(m_rade);
        m_rade = nullptr;
        rade_finalize();
        return false;
    }

    // Returns the synthesizer already primed with silence, which is why there
    // is no warm-up step on the RX path any more — see the synthesis loop.
    //
    // This one IS allowed to fail where `new FARGANState` was not: it returns
    // NULL on allocation failure instead of throwing, so the check is new
    // rather than redundant.
    m_speechDec = rade_speech_dec_open();
    if (!m_speechDec) {
        qCWarning(lcRadeV2Codec) << "rade_speech_dec_open() failed";
        rade_speech_enc_close(m_speechEnc);
        m_speechEnc = nullptr;
        rade_close(m_rade);
        m_rade = nullptr;
        rade_finalize();
        return false;
    }

    // RX runs the default transition band. Filter latency is a fidelity
    // question on this side, not a correctness one — nothing on RX depends on a
    // tail escaping before the stream stops.
    m_rxDownI     = std::make_unique<Resampler>(kWaveformRateHz, kModemRateHz);
    m_rxDownQ     = std::make_unique<Resampler>(kWaveformRateHz, kModemRateHz);
    m_rxUp16to24  = std::make_unique<Resampler>(kSpeechRateHz, kWaveformRateHz);
    m_txDown24to16 = std::make_unique<Resampler>(kWaveformRateHz, kSpeechRateHz);

    // §7.1 T9 obligation 1 — NOT the default transition band.
    //
    // Measured through Resampler::latencySamples(): the default holds 2376
    // input samples (297 ms) of signal inside the FIR, against a 120 ms EOO
    // frame. `ReqTransBand=45` holds 69 (8.6 ms). The far end detects the
    // end-of-over by correlating against a known template, and a filter three
    // times longer than the frame both delays and smears it out of recognition.
    // Nothing errors; the tail simply stops being detectable.
    m_txUp8to24 = std::make_unique<Resampler>(kModemRateHz, kWaveformRateHz,
                                              4096, kTxUpsampleTransBand);

    // Symbols buffered from a previous session cannot align with this one's
    // bit stream, and a frame straddling the two would be pure fabrication.
    if (!m_textChannel) {
        m_textChannel = rade_text_create();
        if (m_textChannel) {
            rade_text_set_rx_callback(m_textChannel, &RADEV2Engine::onTextRx, this);
        } else {
            qCWarning(lcRadeV2Text) << "rade_text_create() failed — no callsign"
                                       " channel this session";
        }
    }
    if (m_textChannel) rade_text_rx_reset(m_textChannel);

    // AETHER_RADE_V2_TX_PEAK_DBFS: target peak level for the transmitted modem
    // audio, in dBFS. Unset or 0 = unity, which is the correct default — see
    // below. -10 is the usual digital-mode target.
    //
    // A bench knob deliberately, not a stored setting: RFC §9.4 says RAD2
    // persists nothing. It exists to answer whether the radio's ALC is acting
    // on us, and on this station it has: RFC §10.17 transmitted the same audio
    // at unity and at -10 dBFS and found every stage of the radio's TX chain,
    // and forward power with it, tracking the input within 0.4 dB. The path is
    // linear; there is no ALC to back off from, because RAD2 audio injects at
    // RM_TX_AGC, downstream of the speech processor the FT8 -10 dBFS
    // convention exists for. Unity is right and backing off only radiates less.
    //
    // The knob stays anyway, and this is a deliberate reversal of the "if no,
    // it should go" note it used to carry. That result is one radio, one drive
    // setting, one band. This is the instrument that produced it, and deleting
    // it would delete the ability to repeat the measurement on a different
    // radio, backend or firmware — for a saving of a branch that is inert at
    // the default.
    m_txGain = 1.0f;
    if (qEnvironmentVariableIsSet("AETHER_RADE_V2_TX_PEAK_DBFS")) {
        bool ok = false;
        const double dbfs = qEnvironmentVariable("AETHER_RADE_V2_TX_PEAK_DBFS").toDouble(&ok);
        if (ok && dbfs < 0.0) {
            // rade_tx() output peaks at ~1.0, so the target IS the gain.
            // Confirmed on air: -10 here produced a tx5 peak of -10.09 dBFS
            // against -0.01 at unity (RFC §10.17). Note "~1.0" is not a hard
            // ceiling — individual samples do land slightly above full scale,
            // one or two per over, and nothing in this path clamps them.
            m_txGain = float(std::pow(10.0, dbfs / 20.0));
            qCInfo(lcRadeV2Codec) << "tx level" << dbfs << "dBFS -> gain" << m_txGain;
        } else if (!ok) {
            qCWarning(lcRadeV2Codec) << "AETHER_RADE_V2_TX_PEAK_DBFS is not a number —"
                                     << "ignoring, transmitting at unity";
        }
    }

    // AETHER_RADE_V2_RX_REAL: feed rade_rx() a REAL signal, as upstream's own
    // reference receiver does, instead of our analytic I+jQ. See the feed site
    // in rxAudio() for why the two are not interchangeable.
    m_rxFeedReal = qEnvironmentVariableIsSet("AETHER_RADE_V2_RX_REAL")
                   && qEnvironmentVariable("AETHER_RADE_V2_RX_REAL") != QLatin1String("0");
    qCInfo(lcRadeV2Codec).nospace()
        << "rx input shape: "
        << (m_rxFeedReal ? "REAL (imag=0, matches upstream rade_rx_wav.c)"
                         : "ANALYTIC (I+jQ, AetherSDR default)");

    m_rxAccumI.clear();
    m_rxAccumQ.clear();
    m_rxFeatAccum.clear();
    m_rxOut24k.clear();
    m_txSpeech16k.clear();
    m_txFeatAccum.clear();
    m_txOut24k.clear();
    m_synced = false;
    m_snrDb  = 0.0f;
    m_textStaleAfterTx = false;
    m_stats  = Stats{};

    // Read BEFORE any audio is fed: rade_rx_v2_init() leaves rx->nin at the
    // nominal symbol length, so this is the baseline every later nin is
    // compared against. Taken from the library, not hardcoded.
    m_ninNominal       = rade_nin(m_rade);
    m_lastCorrectionMs = -1;
    m_lastTelemetryMs  = -1;
    m_lastRxCallsign.clear();
    m_telemetryClock.start();

    qCDebug(lcRadeV2Codec) << "started — n_features=" << rade_n_features_in_out(m_rade)
                      << "n_tx_out=" << rade_n_tx_out(m_rade)
                      << "nin=" << rade_nin(m_rade)
                      << "nin_max=" << rade_nin_max(m_rade)
                      << "tx upsampler latency=" << m_txUp8to24->latencySamples()
                      << "input samples";
    return true;
}

void RADEV2Engine::stop() {
    if (!m_rade) return;

    if (m_speechEnc) {
        rade_speech_enc_close(m_speechEnc);
        m_speechEnc = nullptr;
    }
    if (m_speechDec) {
        rade_speech_dec_close(m_speechDec);
        m_speechDec = nullptr;
    }
    rade_close(m_rade);
    m_rade = nullptr;
    rade_finalize();

    if (m_textChannel) {
        rade_text_destroy(m_textChannel);
        m_textChannel = nullptr;
    }

    m_rxDownI.reset();
    m_rxDownQ.reset();
    m_rxUp16to24.reset();
    m_txDown24to16.reset();
    m_txUp8to24.reset();

    m_txActive = false;
    m_tailQueued = false;
    m_tailDone = false;
    m_synced = false;
    // Catches an RX-only session, which never reaches the end-of-over path.
    RADE_V2_TAP_RX_FLUSH();

    qCDebug(lcRadeV2Codec) << "stopped";
}

bool  RADEV2Engine::isActive() const { return m_rade != nullptr; }
bool  RADEV2Engine::isSynced() const { return m_synced; }
float RADEV2Engine::snrDb() const    { return m_snrDb; }

RADEV2Engine::Stats RADEV2Engine::stats() const { return m_stats; }

double RADEV2Engine::clockOffsetPpm() const {
    // Needs a usable baseline: nominal captured, and enough steps that one
    // correction (SYM_LEN/4 samples) is not the whole measurement. 250 steps is
    // 5 s at 20 ms a step — below that the figure swings wildly, and reporting
    // it would dress noise up as a precise number.
    if (m_ninNominal <= 0 || m_stats.rxSteps < 250) return 0.0;
    const double expected = double(m_stats.rxSteps) * double(m_ninNominal);
    return 1.0e6 * (double(m_stats.rxNinTotal) - expected) / expected;
}

int RADEV2Engine::queuedTxSamples() const {
    return static_cast<int>(m_txOut24k.size());
}

QString RADEV2Engine::versionString() {
    return QStringLiteral("RADE V2 v%1.%2").arg(rade_version()).arg(rade_version_minor());
}

// ───────────────────────────────────────────────────────────────────────────
// RX
// ───────────────────────────────────────────────────────────────────────────

void RADEV2Engine::onRxPassband(const std::vector<std::complex<float>>& block) {
    if (!m_rade || !m_speechDec || block.empty()) return;
    m_stats.rxPacketsIn++;

    // Receive resumes after our own over. Sync may never have visibly dropped
    // (rade_sync() can still report 1), so the sync-loss reset below does not
    // cover this. Upstream resets here too (RADEReceiveStep::reset()).
    if (m_textStaleAfterTx && !m_txActive) {
        m_textStaleAfterTx = false;
        resetRxText();
    }

    // Deinterleave and resample the two components SEPARATELY through
    // identically-configured filters. The block is a genuine analytic signal —
    // §10.3 item 5 measured it one-sided to better than 70 dB, and the stream
    // has already undone the radio's conjugation (§7.1 X2). So there is no
    // Hilbert transform to do here; there is also no real-only shortcut, since
    // discarding Q would re-introduce the mirror image the radio has already
    // removed for us.
    const int n = static_cast<int>(block.size());
    std::vector<float> i(n), q(n);
    for (int k = 0; k < n; ++k) {
        i[size_t(k)] = block[size_t(k)].real();
        q[size_t(k)] = block[size_t(k)].imag();
    }

    // RX1 - the passband as the transport hands it over, already deconjugated
    // (7.1 X2). Feed this to rade_v2_decode_wav to check the front end.
    RADE_V2_TAP_RX_IQ("rx1_passband_24k_iq", kWaveformRateHz, i.data(), q.data(), n);

    const QByteArray i8k = m_rxDownI->process(i.data(), n);
    const QByteArray q8k = m_rxDownQ->process(q.data(), n);
    const int ni = int(i8k.size() / qsizetype(sizeof(float)));
    const int nq = int(q8k.size() / qsizetype(sizeof(float)));
    const int nc = std::min(ni, nq);
    if (nc <= 0) return;
    if (ni != nq) {
        // Identical filters fed identical lengths cannot diverge; if they ever
        // do, the I/Q pairing is off by a sample and everything downstream is
        // quietly wrong rather than broken.
        qCWarning(lcRadeV2Codec) << "I/Q resampler length mismatch" << ni << nq
                            << "— the analytic pairing has slipped";
    }
    const auto* ip = reinterpret_cast<const float*>(i8k.constData());
    const auto* qp = reinterpret_cast<const float*>(q8k.constData());
    // RX2 - what rade_rx() actually receives, after 24->8 kHz.
    RADE_V2_TAP_RX_IQ("rx2_modem_8k_iq", kModemRateHz, ip, qp, nc);

    m_rxAccumI.insert(m_rxAccumI.end(), ip, ip + nc);
    m_rxAccumQ.insert(m_rxAccumQ.end(), qp, qp + nc);

    const int nFeat = rade_n_features_in_out(m_rade);
    std::vector<float>    featOut(static_cast<size_t>(nFeat));
    std::vector<RADE_COMP> rxIn(size_t(rade_nin_max(m_rade)));
    std::vector<float>    speech16k;

    // rade_nin() is RE-READ EVERY ITERATION and must never be hoisted out of
    // this loop. It changes as the receiver tracks timing, and a stale value
    // walks the input pointer off the symbol boundary — the receiver then
    // simply never acquires, with no error and no clue as to why.
    while (int(m_rxAccumI.size()) >= rade_nin(m_rade)) {
        const int nin = rade_nin(m_rade);

        // §10.20 — rade_rx() is level-dependent. It now normalises INTERNALLY:
        // freedv/rade_c 989770e7 ported radae_v2.py's input AGC into the library,
        // on by default, and 3ec7453b replaced its memoryless per-block RMS with a
        // persistent IIR power estimate (AGC_ALPHA 0.99875, tau ~0.1 s). Our own
        // RadeV2RxAgc reproduced the memoryless shape — the one upstream replaced —
        // so it is deleted rather than carried forward. Two cascaded +/-20 dB
        // normalisers is not twice as good; it moves the operating point.
        // Upstream's reference receiver (rade_c src/rade_rx_wav.c) feeds
        // rade_rx() a REAL signal — `iq[i].imag = 0.0f` — reasoning that the
        // negative-frequency mirror of a real signal "is rejected by the OFDM
        // correlators, so no Hilbert transform is needed". We feed a genuine
        // analytic signal instead. Both are right about the mirror, but they
        // are NOT the same level: for identical off-air audio an analytic
        // signal carries twice the power of the real one (x^2 + H{x}^2 vs
        // x^2), and the library's AGC measures real*real + imag*imag
        // (rade_rx_v2.c:379). So we present +3 dB, get scaled 3 dB further
        // down than the reference path, and hand the demodulator carriers a
        // factor sqrt(2) hot. rade_api.h:209 is explicit that the AGC is a
        // +/-20 dB trim around a NOMINAL input level rather than a free
        // normaliser, and that "decode quality is sensitive to input level" —
        // so a standing offset from the reference operating point is worth
        // being able to remove without a rebuild.
        //
        // NOT yet measured: whether the offset survives to the latent decoder
        // or is renormalised downstream. This knob is how we find out.
        for (int k = 0; k < nin; ++k) {
            rxIn[size_t(k)].real = m_rxAccumI[size_t(k)];
            rxIn[size_t(k)].imag = m_rxFeedReal ? 0.0f : m_rxAccumQ[size_t(k)];
        }

        // Mirror of the non-finite input guard upstream added in 79e3374f
        // (rade_rx_v2.c, rade_rx_v2_process()). It tests the block energy and,
        // if it is NaN or Inf, substitutes silence and bumps
        // rade_rx_v2_state::n_nonfinite — which is private and has NO accessor
        // in rade_api.h. Rather than patch the vendored tree to expose it and
        // grow the delta set we just re-derived, run the IDENTICAL test here:
        // same formula, same block, on our side of the call. One pass over 160
        // samples, and the vendor delta set stays as it is.
        //
        // This is a control on OUR feed, not on the library. A single NaN
        // reaching the AGC and BPF IIR states wedges the receiver permanently,
        // and before the guard existed that is exactly how it would have
        // presented: sync lost and never regained, no error, no clue. If this
        // counter stays 0 across a stuttering over, non-finite input is ruled
        // out as the mechanism and upstream's new guard is a no-op for us.
        {
            float blockEnergy = 0.0f;
            for (int k = 0; k < nin; ++k)
                blockEnergy += rxIn[size_t(k)].real * rxIn[size_t(k)].real
                             + rxIn[size_t(k)].imag * rxIn[size_t(k)].imag;
            if (!std::isfinite(blockEnergy)) {
                if (m_stats.rxNonFiniteBlocks == 0) {
                    qCWarning(lcRadeV2Codec).nospace()
                        << "non-finite RX block at step " << m_stats.rxSteps
                        << " (nin=" << nin
                        << "): upstream's guard substitutes silence. Logged once;"
                        << " the running count is in the timing telemetry line.";
                }
                m_stats.rxNonFiniteBlocks++;
            }
        }

        m_rxAccumI.erase(m_rxAccumI.begin(), m_rxAccumI.begin() + nin);
        m_rxAccumQ.erase(m_rxAccumQ.begin(), m_rxAccumQ.begin() + nin);

        int hasEoo = 0;
        // eoo_out is V1's LDPC text payload; V2 carries its callsign inline
        // instead (§9.2), so there is nothing to collect from the EOO frame.
        const int nOut = rade_rx(m_rade, featOut.data(), &hasEoo, nullptr, rxIn.data());

        // ─── Symbol-timing telemetry ─────────────────────────────────
        // Sampled AFTER the step, so delta_hat reflects what this step did.
        m_stats.rxSteps++;
        m_stats.rxNinTotal += quint64(nin);

        if (nin != m_ninNominal && m_ninNominal > 0) {
            m_stats.rxTimingCorrections++;
            const qint64 nowMs = m_telemetryClock.elapsed();
            const qint64 sinceMs = (m_lastCorrectionMs < 0) ? -1 : nowMs - m_lastCorrectionMs;
            m_lastCorrectionMs = nowMs;

            // The interval is the measurement. A steady clock offset puts one
            // correction every SYM_LEN/4 samples of accumulated drift, so
            // ppm = 1e6 * (SYM_LEN/4) / (Fs * interval_s) — and a REGULAR
            // interval that differs per station is the signature we are testing
            // for. An irregular one refutes the clock-offset model outright.
            struct rade_stats st;
            rade_get_stats(m_rade, &st);
            qCInfo(lcRadeV2Timing).nospace().noquote()
                << "timing correction: nin=" << nin << " (nominal " << m_ninNominal
                << "), interval=" << (sinceMs < 0 ? QStringLiteral("first")
                                                   : QString::number(sinceMs / 1000.0, 'f', 2) + QStringLiteral(" s"))
                << ", delta_hat=" << st.delta_hat << " delta_hat_g=" << st.delta_hat_g
                << " (lag " << (st.delta_hat_g - st.delta_hat) << ")"
                << ", snr=" << st.snr_est << " dB, foff=" << st.freq_offset << " Hz"
                << ", ppm(nin)=" << QString::number(clockOffsetPpm(), 'f', 1)
                << " ppm(rade)="
                << QString::number(double(rade_clock_offset_ppm(m_rade)), 'f', 1)
                << ", from=" << (m_lastRxCallsign.isEmpty() ? QStringLiteral("?")
                                                            : m_lastRxCallsign);
        }

        // Periodic line at ~1 Hz. Per-step would be 50/s and unreadable; this
        // exists so a session has a continuous record of delta_hat ramping
        // BETWEEN corrections, which is what distinguishes a steady clock
        // offset from a receiver hunting on noise.
        {
            const qint64 nowMs = m_telemetryClock.elapsed();
            if (m_lastTelemetryMs < 0 || nowMs - m_lastTelemetryMs >= 1000) {
                m_lastTelemetryMs = nowMs;
                struct rade_stats st;
                rade_get_stats(m_rade, &st);

                // Input level, in dB relative to the AGC's target RMS. The AGC
                // multiplies the input by `gain` to reach a fixed target, so
                // -20*log10(gain) IS a calibrated relative level meter. It is
                // arithmetic on the sample stream, not a DSP estimate, which
                // makes it the series to trust whenever the SNR estimate is
                // itself in question.
                //
                // Decomposing it with the SNR separates the only two mechanisms
                // that can move the level, which is the entire point:
                //     total = signal + noise
                //     noise = total - 10*log10(1 + 10^(snr/10))
                //
                // A fade OUT ON THE RF PATH drops `sig` and leaves `nf` flat.
                // Anything inside our own receive chain -- attenuation, a gain
                // bug, a dropped buffer, the radio's own slice AGC -- scales
                // signal and noise together, moving BOTH by the same amount
                // while leaving the SNR untouched. Logging nf beside level is
                // therefore the control: it tells the two apart from a single
                // over, with no post-hoc analysis and no second capture.
                const double levelDb = (st.gain > 0.0f)
                                           ? -20.0 * std::log10(double(st.gain))
                                           : 0.0;
                const double nfDb =
                    levelDb - 10.0 * std::log10(1.0 + std::pow(10.0, double(st.snr_est) / 10.0));

                qCDebug(lcRadeV2Timing).nospace().noquote()
                    << "rx telemetry: sync=" << st.sync
                    << " delta_hat=" << st.delta_hat << " delta_hat_g=" << st.delta_hat_g
                    << " foff=" << st.freq_offset << " Hz gain=" << st.gain
                    << " level=" << QString::number(levelDb, 'f', 1) << " dBr"
                    << " nf=" << QString::number(nfDb, 'f', 1) << " dBr"
                    << " snr=" << st.snr_est << " dB"
                    << " | corrections=" << m_stats.rxTimingCorrections
                    << " steps=" << m_stats.rxSteps
                    << " ppm(nin)=" << QString::number(clockOffsetPpm(), 'f', 1)
                    << " ppm(rade)="
                    << QString::number(double(rade_clock_offset_ppm(m_rade)), 'f', 1)
                    << " mistune=" << mistuneLabel(rade_mistune(m_rade))
                    << " nonfinite=" << m_stats.rxNonFiniteBlocks
                    << " from=" << (m_lastRxCallsign.isEmpty() ? QStringLiteral("?")
                                                               : m_lastRxCallsign);
            }
        }
        if (nOut > 0) {
            m_stats.rxFramesDecoded++;
            m_rxFeatAccum.insert(m_rxFeatAccum.end(),
                                 featOut.begin(), featOut.begin() + nOut);
            // One symbol per successful step, and ONLY on a successful step —
            // rade_api.h documents the value as valid after rade_rx() returns
            // > 0. Sampling it unconditionally would feed the framer stale
            // repeats and desynchronise the bit stream against the sender's.
            const float symbol = rade_rx_get_data_symbol(m_rade);
            emit dataSymbolReceived(symbol);
            // Upstream's framer calls back on a CRC-valid LDPC decode; see
            // onTextRx(). The raw signal above is deliberately kept alongside
            // it — raw symbols are what you want when framing misbehaves.
            if (m_textChannel) rade_text_rx_symbol(m_textChannel, symbol);
        }

        while (int(m_rxFeatAccum.size()) >= kFeaturesPerFrame) {
            // The explicit FARGAN warm-up that stood here is GONE, and that is
            // not a behaviour change — it is the same code, moved behind the
            // API. It called fargan_cont() on two all-zero buffers sized
            // 2 * LPCNET_FRAME_SIZE and kFarganWarmupFrames * kFeaturesPerFrame;
            // rade_speech_dec_open() ends in rade_speech_dec_prime(), which is
            // fargan_init() then fargan_cont() on all-zero buffers sized
            // FARGAN_CONT_SAMPLES and 5 * NB_TOTAL_FEATURES. Checked in the
            // vendored Opus headers rather than assumed: FARGAN_CONT_SAMPLES is
            // 320 and LPCNET_FRAME_SIZE is 160, NB_TOTAL_FEATURES is 36 and
            // kFarganWarmupFrames was 5. Both buffers match in size and in
            // content, so the only difference is that priming now happens once
            // at open() instead of lazily on the first frame. m_farganWarmedUp
            // went with it; rade_speech_dec_reset() re-primes if ever needed.
            float pcm[RADE_SPEECH_FRAME_SAMPLES];
            rade_speech_dec_frame(m_speechDec, m_rxFeatAccum.data(), pcm);
            RADE_V2_TAP_RX("rx3_speech_16k_mono", kSpeechRateHz, 1, pcm, RADE_SPEECH_FRAME_SAMPLES);
            speech16k.insert(speech16k.end(), pcm, pcm + RADE_SPEECH_FRAME_SAMPLES);
            m_rxFeatAccum.erase(m_rxFeatAccum.begin(),
                                m_rxFeatAccum.begin() + kFeaturesPerFrame);
        }
    }

    if (!speech16k.empty()) {
        const QByteArray up = m_rxUp16to24->process(speech16k.data(),
                                                    int(speech16k.size()));
        const auto* up24 = reinterpret_cast<const float*>(up.constData());
        const int nUp = int(up.size() / qsizetype(sizeof(float)));

        // RX4 — what goes BACK to the radio, after the 16->24 kHz stage. The
        // counterpart of tx5, and the last point that is still ours: under §9.1
        // decision B the operator hears RAD2 through the radio's own audio, so
        // if rx3 sounds right and the slice does not, the damage is between
        // here and the transport rather than in the vocoder.
        RADE_V2_TAP_RX("rx4_out_24k_mono", kWaveformRateHz, 1, up24, nUp);

        m_rxOut24k.insert(m_rxOut24k.end(), up24, up24 + nUp);
    }

    // Hand it back in the radio's own packet size (§7.1 X1). Anything left over
    // stays queued rather than going out as a short packet, so the return
    // stream keeps one steady cadence.
    while (int(m_rxOut24k.size()) >= kEmitBlockSamples) {
        std::vector<float> out(m_rxOut24k.begin(),
                               m_rxOut24k.begin() + kEmitBlockSamples);
        m_rxOut24k.erase(m_rxOut24k.begin(), m_rxOut24k.begin() + kEmitBlockSamples);
        m_stats.rxSpeechSamples += quint64(out.size());
        emit decodedAudioReady(out);
    }

    const bool synced = rade_sync(m_rade) != 0;
    if (synced != m_synced) {
        m_synced = synced;
        if (!synced) { resetRxText(); }
        emit syncChanged(synced);
    }
    if (synced) {
        const float snr = float(rade_snrdB_3k_est(m_rade));
        if (std::abs(snr - m_snrDb) >= 0.1f) {
            m_snrDb = snr;
            emit snrChanged(snr);
        }
        emit freqOffsetChanged(float(rade_freq_offset(m_rade)));
    }
}

// ───────────────────────────────────────────────────────────────────────────
// TX
// ───────────────────────────────────────────────────────────────────────────

void RADEV2Engine::beginTx() {
    if (!m_rade) return;

    m_txActive   = true;
    m_textStaleAfterTx = true;
    m_tailQueued = false;
    m_tailDone   = false;
    m_txSpeech16k.clear();
    m_txFeatAccum.clear();
    m_txOut24k.clear();
    // No TX-side text reset here, deliberately. rade_text exposes
    // rade_text_rx_reset() but nothing for TX: the block cycle runs
    // continuously and is only re-seeded by rade_text_generate_tx_string().
    // freedv-gui does the same, and matching it matters more than restarting
    // the cycle per over would — a receiver joining mid-over relies on copies
    // being back-to-back, which restarting would not improve.
    m_stats.txTailSamples = 0;

    // One tap set per over: cleared here, written when the tail is out.
    RADE_V2_TAP_TX_RESET();

    // Mandatory, not hygiene: flush() is TERMINAL, so the upsampler used for
    // the previous over refuses to process anything until it is reset. Skipping
    // this makes the *second* transmission silent while the first was fine —
    // the worst possible shape for a bug to have.
    m_txDown24to16->reset();
    m_txUp8to24->reset();

    qCDebug(lcRadeV2Codec) << "tx begin";
}

void RADEV2Engine::feedTxAudio(const QByteArray& stereo24k) {
    if (!m_rade || !m_speechEnc || !m_txActive || m_tailQueued) return;
    if (stereo24k.isEmpty()) return;

    const auto* src = reinterpret_cast<const float*>(stereo24k.constData());
    const int frames = int(stereo24k.size() / qsizetype(2 * sizeof(float)));
    if (frames <= 0) return;

    // TX1 — the mic, exactly as AudioEngine hands it over. If this is silent
    // the whole question of "why was the audio wrong" is answered here.
    RADE_V2_TAP_TX("tx1_mic_24k_stereo", kWaveformRateHz, 2, src, frames);

    const QByteArray mono16k = m_txDown24to16->processStereoToMono(src, frames);
    const auto* mf = reinterpret_cast<const float*>(mono16k.constData());
    const int nMono = int(mono16k.size() / qsizetype(sizeof(float)));
    // TX2 — what lpcnet actually analyses, after the 24->16 kHz stage.
    RADE_V2_TAP_TX("tx2_speech_16k_mono", kSpeechRateHz, 1, mf, nMono);

    m_txSpeech16k.reserve(m_txSpeech16k.size() + size_t(nMono));
    for (int k = 0; k < nMono; ++k)
        m_txSpeech16k.push_back(
            qint16(std::clamp(mf[k] * 32768.0f, -32768.0f, 32767.0f)));

    encodePendingFeatures(/*drain=*/false);
}

void RADEV2Engine::encodePendingFeatures(bool drain) {
    // Speech → lpcnet features, one 10 ms frame at a time.
    while (int(m_txSpeech16k.size()) >= RADE_SPEECH_FRAME_SAMPLES
           || (drain && !m_txSpeech16k.empty())) {
        std::vector<qint16> frame(RADE_SPEECH_FRAME_SAMPLES, 0);
        const int take = std::min<int>(RADE_SPEECH_FRAME_SAMPLES, int(m_txSpeech16k.size()));
        std::copy(m_txSpeech16k.begin(), m_txSpeech16k.begin() + take, frame.begin());
        m_txSpeech16k.erase(m_txSpeech16k.begin(), m_txSpeech16k.begin() + take);

        float features[kFeaturesPerFrame];
        // NOT purely mechanical: the old call passed arch=0, pinning the scalar
        // reference path. rade_speech_enc_frame() passes the arch that
        // opus_select_arch() picked at open(), so this now runs the same SIMD
        // path as upstream and as freedv-gui. That is the point — it is what
        // the library is tested with — but it can move the feature values in
        // the last bits, so it is a declared change, not a silent one.
        rade_speech_enc_frame(m_speechEnc, frame.data(), features);
        m_txFeatAccum.insert(m_txFeatAccum.end(), features, features + kFeaturesPerFrame);
    }

    // Features → modem. One step = rade_n_features_in_out() floats ≈ 40 ms.
    const int nFeat  = rade_n_features_in_out(m_rade);
    const int nTxOut = rade_n_tx_out(m_rade);
    std::vector<RADE_COMP> txOut(static_cast<size_t>(nTxOut));
    std::vector<float>     modem(static_cast<size_t>(nTxOut));

    while (int(m_txFeatAccum.size()) >= nFeat
           || (drain && !m_txFeatAccum.empty())) {
        std::vector<float> featIn(size_t(nFeat), 0.0f);
        const int take = std::min<int>(nFeat, int(m_txFeatAccum.size()));
        std::copy(m_txFeatAccum.begin(), m_txFeatAccum.begin() + take, featIn.begin());
        m_txFeatAccum.erase(m_txFeatAccum.begin(), m_txFeatAccum.begin() + take);

        // §9.2 — one inline BPSK symbol per step, immediately before the encode.
        // The placement is fixed by rade_api.h; the framing above it is now
        // upstream's LDPC(112,56) scheme rather than our interim one, so this is
        // the wire format freedv-gui transmits. rade_text cycles its own block
        // sequence internally and returns +/-1.0 directly.
        if (m_textChannel) {
            rade_tx_set_data_symbol(m_rade, rade_text_tx_next_symbol(m_textChannel));
        }

        const int n = rade_tx(m_rade, txOut.data(), featIn.data());
        if (n <= 0) {
            qCWarning(lcRadeV2Codec) << "rade_tx() produced" << n << "samples";
            continue;
        }
        m_stats.txSteps++;
        for (int k = 0; k < n; ++k) modem[size_t(k)] = txOut[size_t(k)].real;

        // TX3 — the modem's own complex output, I and Q as a stereo pair. This
        // is the one that can be fed straight back into rade_rx: it is what a
        // perfect receiver would recover, so it separates "we modulated wrong"
        // from "the chain after us damaged it".
        // TX4 — the real part alone, which is what actually becomes audio
        // (§7.1 E2). The gap between TX3 and TX4 is the image we deliberately
        // accept, not a defect.
#ifdef RADE_V2_WAV_TAP
        {
            // Braces, not parens: `std::vector<float> re(size_t(n))` is a
            // function declaration, not a vector (most vexing parse).
            std::vector<float> re(size_t(n), 0.0f), im(size_t(n), 0.0f);
            for (int k = 0; k < n; ++k) { re[size_t(k)] = txOut[size_t(k)].real;
                                          im[size_t(k)] = txOut[size_t(k)].imag; }
            RADE_V2_TAP_TX_IQ("tx3_modem_8k_iq", kModemRateHz, re.data(), im.data(), n);
        }
#endif
        RADE_V2_TAP_TX("tx4_modem_8k_real", kModemRateHz, 1, modem.data(), n);

        queueModem(modem.data(), n);
    }
}

void RADEV2Engine::queueModem(const float* modem8k, int count) {
    if (count <= 0) return;

    // Real part only. The modem's output is already a passband signal centred
    // in the audio band, and what goes on the air is audio (§7.1 E2) — the
    // imaginary component here is the analytic partner, not a second channel.
    const QByteArray up = m_txUp8to24->process(modem8k, count);
    const auto* p = reinterpret_cast<const float*>(up.constData());
    int n = int(up.size() / qsizetype(sizeof(float)));

    // Operator TX level. V1 never needed one in code because its modem audio
    // goes out through DAX, where the operator sets the level exactly as they
    // do for WSJT-X. V2 bypasses DAX entirely and hands audio straight to the
    // waveform stream, so without this there is NO level control anywhere in
    // the path and we transmit whatever rade_tx() produces — measured at
    // -0.1 dBFS peak, about 10 dB hotter than the digital-mode convention.
    //
    // That is fine here, and being 10 dB hotter is not a defect: the radio's
    // TX path is linear across at least that range (RFC §10.17), and RAD2
    // injects downstream of the ALC the convention exists to protect. This
    // knob is for measurement, not for routine backing-off.
    //
    // Applied AFTER the upsampler so the tx5 tap reports the level actually
    // transmitted rather than a pre-gain figure that would quietly lie.
    if (m_txGain != 1.0f) {
        auto* w = reinterpret_cast<float*>(const_cast<char*>(up.constData()));
        for (int k = 0; k < n; ++k) w[k] *= m_txGain;
    }

    // TX5 — what actually goes to the radio, after the 8->24 kHz upsampler
    // (§7.1 T9). THE tap for a level question: peak/rms here is the amplitude
    // the waveform stream carries, and nothing downstream of us changes it.
    RADE_V2_TAP_TX("tx5_out_24k_mono", kWaveformRateHz, 1, p, n);

    m_txOut24k.insert(m_txOut24k.end(), p, p + n);
}

void RADEV2Engine::onTxClockTick(int samples, bool synthesized) {
    if (!m_rade) return;
    if (!m_txActive) return;

    if (synthesized && !m_tailQueued) {
        // The transport only synthesizes during its drain, which it enters on
        // requestEndTx(). Seeing one before endTx() means the two lifecycles
        // have been wired to different events, and the tail is about to be
        // clocked out before it has been generated.
        qCWarning(lcRadeV2Codec) << "synthesized tick before endTx() — the transport "
                               "is draining a tail the codec has not queued";
    }
    m_stats.txTicks++;
    serveTick(samples > 0 ? samples : kEmitBlockSamples);
}

void RADEV2Engine::serveTick(int samples) {
    const int have = int(m_txOut24k.size());
    const int take = std::min(samples, have);

    if (take > 0) {
        std::vector<float> out(m_txOut24k.begin(), m_txOut24k.begin() + take);
        m_txOut24k.erase(m_txOut24k.begin(), m_txOut24k.begin() + take);

        if (!m_tailQueued && take < samples) {
            // Mid-over starvation. Pad rather than short-change the packet: the
            // radio holds TX through an underrun (§7.1 T4), and keeping the
            // sample clock honest costs one glitch instead of a permanent
            // offset between our stream and the radio's.
            //
            // ⚠ The reasoning is right about the sample clock and wrong about
            // the cost. Zeros written into the middle of an OFDM symbol smear
            // the carriers across the gaps between them, and the modulation is
            // gone long before the levels move — see §10.19. If the underrun
            // count logged at end-of-over is non-zero, THIS is the line to fix,
            // and the fix is a pre-buffer so the queue never runs dry between
            // the modem's 40 ms frames, not a different padding value.
            out.resize(size_t(samples), 0.0f);
            m_stats.txUnderruns++;
        }
        // TX6 — what LEAVES, after any starvation padding. tx5 is written
        // upstream of this queue and therefore records the modem's ideal
        // output rather than the transmitted waveform; on a starved over the
        // two differ, and only this one can be compared against a receiver.
        RADE_V2_TAP_TX("tx6_emitted_24k_mono", kWaveformRateHz, 1,
                       out.data(), int(out.size()));
        emit modulatedAudioReady(out);
    } else if (!m_tailQueued) {
        m_stats.txUnderruns++;
        std::vector<float> silence(size_t(samples), 0.0f);
        RADE_V2_TAP_TX("tx6_emitted_24k_mono", kWaveformRateHz, 1,
                       silence.data(), int(silence.size()));
        emit modulatedAudioReady(silence);
    }

    // The tail is done when the queue it was appended to has actually gone out
    // — not when it was generated. §7.1 T9 obligation 3: because flush() put
    // the filter's remaining memory INTO this queue, draining it is exactly
    // "EOO plus resampler latency emitted", with nothing left to estimate.
    if (m_tailQueued && !m_tailDone && m_txOut24k.empty()) {
        m_tailDone = true;
        m_txActive = false;
        qCDebug(lcRadeV2Codec) << "tx tail complete —" << m_stats.txTailSamples
                          << "tail samples ≈" << msAt24k(int(m_stats.txTailSamples)) << "ms";

        // Underruns were counted from the first over and read by nobody, which
        // is how they stayed invisible while being the leading suspect for
        // §10.19: serveTick() pads a starved tick with ZEROS, and zeros punched
        // into an OFDM symbol smear the carriers into the gaps. Every level
        // measurement still looks perfect, and so does the tx5 tap — the tap is
        // written upstream of the padding, so it records a waveform we did not
        // actually transmit.
        //
        // Reported per over, and as a WARNING when non-zero, because "0.0%" is
        // the result that clears the hypothesis and it has to be visible to do
        // that.
        if (m_stats.txTicks > 0) {
            const double pct = 100.0 * double(m_stats.txUnderruns) / double(m_stats.txTicks);
            if (m_stats.txUnderruns > 0) {
                qCWarning(lcRadeV2Codec).nospace()
                    << "tx underruns " << m_stats.txUnderruns << " of " << m_stats.txTicks
                    << " ticks (" << QString::number(pct, 'f', 1)
                    << "%) — each one emitted a zero-filled packet mid-symbol";
            } else {
                qCInfo(lcRadeV2Codec) << "tx underruns 0 of" << m_stats.txTicks << "ticks";
            }
        }
        // One tap set per over, written once the tail is actually out so the
        // files include the EOO rather than stopping at the last voice frame.
        RADE_V2_TAP_TX_FLUSH();
        emit txTailComplete();
    }
}

void RADEV2Engine::endTx() {
    // Every exit path answers, so a caller holding PTT until txTailComplete()
    // can never be left holding it.
    if (!m_rade || !m_txActive || m_tailQueued) {
        if (!m_tailDone) {
            m_tailDone = true;
            // Both, and in this order. The transport has to be told to drain
            // even when there is nothing to drain, or a caller holding PTT
            // until readyToUnkey() waits for a signal that never comes.
            emit txTailQueued();
            emit txTailComplete();
        }
        return;
    }

    // Drain the voice pipeline first: a partial lpcnet frame and a partial
    // feature step are zero-padded out, so the EOO follows the last real speech
    // rather than being spliced in front of it.
    encodePendingFeatures(/*drain=*/true);

    const int before = int(m_txOut24k.size());

    const int nEoo = rade_n_tx_eoo_out(m_rade);
    if (nEoo > 0) {
        // rade_api.h marks this "V1 only" and the header is WRONG —
        // rade_api.c:207 dispatches on RADE_MODE_V2 to rade_tx_v2_eoo().
        // Pinned by rade_v2_codec_test::eooApiWorksForV2(), because a reader
        // trusting the comment would build around an EOO that does not exist.
        std::vector<RADE_COMP> eoo(static_cast<size_t>(nEoo));
        const int n = rade_tx_eoo(m_rade, eoo.data());
        if (n > 0) {
            std::vector<float> mono(static_cast<size_t>(n));
            for (int k = 0; k < n; ++k) mono[size_t(k)] = eoo[size_t(k)].real;
            queueModem(mono.data(), n);
        } else {
            qCWarning(lcRadeV2Codec) << "rade_tx_eoo() returned" << n
                                << "— the far end will not see an end-of-over";
        }
    }

    // §7.1 T9 obligation 2. Without this the last ~8.6 ms of the EOO stays
    // inside the FIR and is never transmitted: the frame goes out truncated,
    // the correlation at the far end weakens, and nothing anywhere reports a
    // problem. The recovered samples land in the same queue as everything else,
    // which is what makes obligation 3 a queue-empty check instead of a guess.
    const QByteArray flushed = m_txUp8to24->flush();
    if (!flushed.isEmpty()) {
        const auto* p = reinterpret_cast<const float*>(flushed.constData());
        const int n = int(flushed.size() / qsizetype(sizeof(float)));
        m_txOut24k.insert(m_txOut24k.end(), p, p + n);
    }

    m_stats.txTailSamples = quint64(int(m_txOut24k.size()) - before);
    m_tailQueued = true;
    qCDebug(lcRadeV2Codec) << "tx end — tail queued:" << m_stats.txTailSamples
                      << "samples ≈" << msAt24k(int(m_stats.txTailSamples)) << "ms";

    // Starts the transport's synthesized clock (§7.1 T3) — without which the
    // tail is never transmitted and nothing ever releases PTT. After the queue
    // is filled rather than before, which closes a (microsecond-wide) window
    // for free; see the signal's declaration for how little that buys.
    emit txTailQueued();

    // An over with nothing queued at all still has to answer.
    if (m_txOut24k.empty()) {
        m_tailDone = true;
        m_txActive = false;
        emit txTailComplete();
    }
}

void RADEV2Engine::cancelTx() {
    // §7.1 T8 — the chain is already wrong, so there is no tail worth flushing;
    // stop rather than keep feeding it. PTT is still held on our say-so, so the
    // answer goes out on this path too.
    m_txOut24k.clear();
    m_txSpeech16k.clear();
    m_txFeatAccum.clear();
    m_txActive   = false;
    m_tailQueued = false;
    if (!m_tailDone) {
        m_tailDone = true;
        // Same pair, same order, as every other exit. A cancel that skipped
        // txTailQueued() would leave a transport still in Voice with nothing
        // able to move it, and the caller holding PTT until the tail timeout
        // rescued it 500 ms later.
        emit txTailQueued();
        emit txTailComplete();
    }
}

// The far end's position in its text cycle is lost across a break in reception,
// and rade_text combines repeats by arrival count, so symbols from before the
// break must not be combined with those after it. They may not even be from the
// same station.
void RADEV2Engine::resetRxText() {
    if (!m_textChannel) return;
    rade_text_rx_reset(m_textChannel);
    m_stats.rxTextResets++;
}

void RADEV2Engine::onTextRx(void* /*rt*/, const char* text, int length, void* state) {
    auto* self = static_cast<RADEV2Engine*>(state);
    if (!self || !text || length <= 0) return;

    const QString decoded = QString::fromLatin1(text, length);

    // Upstream fires this on every CRC-valid copy, repeats included —
    // de-duplication is the consumer's policy, not the protocol's. A repeat is
    // also real evidence the link is still up, so it is not noise.
    qCDebug(lcRadeV2Text) << "rx text" << decoded;

    // Kept so a timing-correction line can name the talker. The open question
    // is whether the correction rate is a property of the STATION (its clock)
    // rather than of the signal, and an unattributed interval series cannot
    // answer that.
    self->m_lastRxCallsign = decoded;

    // A CRC-8-validated LDPC(112,56) codeword, accepted only when belief
    // propagation converged AND the codeword won its rotation sweep uniquely.
    // That is a far stronger oracle than rade_sync(), which §7.1b showed stays
    // lit through a sideband error — so this is the decode-confidence signal
    // RFC §9.3 gate (c) was waiting for. Confidence is reported as 1.0 because
    // upstream only calls back on frames that already passed every check; it is
    // not a soft measure any more, and inventing a fractional one would be
    // worse than saying so.
    emit self->textDecoded(decoded, 1.0f);
}

void RADEV2Engine::setTxCallsign(const QString& callsign) {
    if (!m_textChannel) {
        m_textChannel = rade_text_create();
        if (m_textChannel)
            rade_text_set_rx_callback(m_textChannel, &RADEV2Engine::onTextRx, this);
    }
    if (!m_textChannel) return;

    // Upstream's alphabet is 0-9 A-Z and '/' only, max 32 characters, and it
    // drops anything else. Passing the raw string is correct: doing our own
    // sanitising first would only diverge from what the far end expects.
    const QByteArray utf8 = callsign.toUtf8();
    rade_text_generate_tx_string(m_textChannel, utf8.constData(), int(utf8.size()));

    // Block count is ceil(chars/8), each block an LDPC(112,56) codeword at one
    // symbol per ~40 ms step = 4.48 s per block. Upstream cycles the blocks
    // internally, so consecutive copies stay back-to-back and a receiver
    // joining mid-over picks up the next one.
    const int chars  = int(utf8.size() < 32 ? utf8.size() : 32);
    const int blocks = chars > 0 ? (chars + 7) / 8 : 1;
    qCDebug(lcRadeV2Text) << "tx text" << callsign << "—" << blocks
                          << "LDPC(112,56) block(s)," << blocks * 4.48
                          << "s per full cycle at 25 bit/s";
}

#else   // !HAVE_RADE_V2 — feature enabled, codec not vendored

// ENABLE_RADE_V2 defines AETHER_ENABLE_RADE_V2 whether or not
// third_party/radae_v2 is present, so the transport and its guards still build
// in a sparse checkout. The engine cannot: it IS the codec. Fail at start()
// with a reason rather than at link with a missing symbol.

RADEV2Engine::RADEV2Engine(QObject* parent) : QObject(parent) {}
RADEV2Engine::~RADEV2Engine() = default;

bool RADEV2Engine::start() {
    qCWarning(lcRadeV2Codec) << "built without the RADE V2 codec (HAVE_RADE_V2 undefined) "
                           "— see third_party/radae_v2/AETHER_VENDORING.md";
    return false;
}

void  RADEV2Engine::stop() {}
bool  RADEV2Engine::isActive() const { return false; }
bool  RADEV2Engine::isSynced() const { return false; }
float RADEV2Engine::snrDb() const    { return 0.0f; }
RADEV2Engine::Stats RADEV2Engine::stats() const { return m_stats; }
double RADEV2Engine::clockOffsetPpm() const { return 0.0; }
int   RADEV2Engine::queuedTxSamples() const { return 0; }
QString RADEV2Engine::versionString() { return {}; }

void RADEV2Engine::onRxPassband(const std::vector<std::complex<float>>&) {}
void RADEV2Engine::onTxClockTick(int, bool) {}
void RADEV2Engine::feedTxAudio(const QByteArray&) {}
void RADEV2Engine::beginTx() {}
void RADEV2Engine::endTx() { emit txTailQueued(); emit txTailComplete(); }
void RADEV2Engine::cancelTx() { emit txTailQueued(); emit txTailComplete(); }
void RADEV2Engine::setTxCallsign(const QString&) {}
void RADEV2Engine::encodePendingFeatures(bool) {}
void RADEV2Engine::queueModem(const float*, int) {}
void RADEV2Engine::serveTick(int) {}

#endif  // HAVE_RADE_V2

}  // namespace AetherSDR

#endif  // AETHER_ENABLE_RADE_V2

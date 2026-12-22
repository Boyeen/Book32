#pragma once
#include <Arduino.h>
#include <esp_heap_caps.h>
#include <math.h>
#include <string.h>
#include <algorithm>

// One channel of 16-bit samples from one rate to another: a 24-tap windowed
// sinc (Blackman), 64 phases, cut off at 0.45 of the lower rate, all in
// fixed point (Q14 taps, a 32-bit phase accumulator). The players' earlier
// float version (32 taps, double positions) cost so much at 44.1 kHz stereo
// out (books to earbuds) that its task starved the main loop on its core:
// sound crackled and the panel's scan slowed and streaked. A copy when the
// rates are the same.
//
// Feed each call's input whole (up to a few thousand samples); two
// instances fed the same lengths stay in step (left and right).
class AudioResampler {
public:
    static constexpr int TAPS = 24, HALF = TAPS / 2, PHASE_BITS = 6, PHASES = 1 << PHASE_BITS;

    bool begin() {
        _table = alloc(PHASES * TAPS);
        _buf = alloc(BUF_SIZE);
        return _table && _buf;
    }
    void end() {
        free(_table);
        free(_buf);
        _table = _buf = nullptr;
    }
    void reset() { _rate = 0; }

    size_t process(const int16_t* in, size_t n, unsigned rate, unsigned outRate, int16_t* out, size_t maxOut) {
        if (rate == outRate) {
            _rate = 0;  // a later change of rate starts the filter afresh
            const size_t m = std::min(n, maxOut);
            memcpy(out, in, m * sizeof(int16_t));
            return m;
        }
        if (rate != _rate || outRate != _outRate) setup(rate, outRate);
        size_t produced = 0, i = 0;
        while (i < n) {
            const size_t take = std::min(n - i, BUF_SIZE - _len);
            if (!take) break;  // output full and the history with it: drop the rest
            memcpy(_buf + _len, in + i, take * sizeof(int16_t));
            _len += take;
            i += take;
            // The window covers _idx - HALF + 1 .. _idx + HALF.
            while (_idx + HALF < _len && produced < maxOut) {
                const int16_t* h = _table + (_frac >> (32 - PHASE_BITS)) * TAPS;
                const int16_t* x = _buf + (_idx - HALF + 1);
                int32_t acc = 1 << 13;
                for (int k = 0; k < TAPS; ++k) acc += int32_t(x[k]) * h[k];
                acc >>= 14;
                out[produced++] = int16_t(acc > 32767 ? 32767 : acc < -32768 ? -32768 : acc);
                const uint32_t f = _frac + _stepFrac;
                _idx += _stepInt + (f < _frac ? 1 : 0);
                _frac = f;
            }
            const size_t drop = _idx + 1 > size_t(HALF) ? _idx + 1 - HALF : 0;
            if (drop) {
                memmove(_buf, _buf + drop, (_len - drop) * sizeof(int16_t));
                _len -= drop;
                _idx -= drop;
            }
        }
        return produced;
    }

private:
    static constexpr size_t BUF_SIZE = 4096;

    static int16_t* alloc(size_t samples) {
        // PSRAM: internal RAM is short with Bluetooth up; these stay in cache.
        auto* p = static_cast<int16_t*>(heap_caps_malloc(samples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!p) p = static_cast<int16_t*>(malloc(samples * sizeof(int16_t)));
        return p;
    }

    void setup(unsigned rate, unsigned outRate) {
        _rate = rate;
        _outRate = outRate;
        _stepInt = rate / outRate;
        _stepFrac = uint32_t((uint64_t(rate % outRate) << 32) / outRate);
        const double fc = 0.45 * std::min(rate, outRate) / double(rate);
        double row[TAPS];
        for (int p = 0; p < PHASES; ++p) {
            double sum = 0;
            for (int k = 0; k < TAPS; ++k) {
                const double d = (k - HALF + 1) - double(p) / PHASES;
                const double x = 2 * fc * d;
                const double sinc = fabs(x) < 1e-9 ? 1.0 : sin(M_PI * x) / (M_PI * x);
                const double t = d / HALF;  // -1..1
                const double w = fabs(t) >= 1 ? 0 : 0.42 + 0.5 * cos(M_PI * t) + 0.08 * cos(2 * M_PI * t);
                row[k] = 2 * fc * sinc * w;
                sum += row[k];
            }
            // Q14, each phase summing to exactly 1 (no level wobble between phases).
            int16_t* q = _table + p * TAPS;
            int32_t total = 0;
            for (int k = 0; k < TAPS; ++k) total += q[k] = int16_t(lrint(row[k] / sum * 16384));
            q[HALF - 1] += int16_t(16384 - total);
        }
        // History starts silent, the first output centred on the first input.
        _len = TAPS;
        memset(_buf, 0, TAPS * sizeof(int16_t));
        _idx = HALF;
        _frac = 0;
    }

    unsigned _rate = 0, _outRate = 0;
    uint32_t _stepInt = 1, _stepFrac = 0, _frac = 0;
    size_t _idx = 0, _len = 0;
    int16_t* _table = nullptr;
    int16_t* _buf = nullptr;
};

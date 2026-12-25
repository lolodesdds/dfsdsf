// Defka Tune: pitch detection (YIN) + pitch-synchronous overlap-add (formants preserved)
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace defka {

struct Params {
    int   key = 0;                  // 0 = C
    uint16_t scaleMask = 0xFFF;     // bit i = semitone i above key
    float retuneMs = 20, humanize = 0, vibrato = 50, amount = 100, flex = 0;
    float detune = 0, transpose = 0, formant = 0, refA4 = 440, mix = 100, gainDb = 0;
    int   range = 1;                // 0 low, 1 mid, 2 high
    bool  midiMode = false;
};

struct Frame { float in = -1, out = -1; };   // MIDI note numbers, -1 = unvoiced

class Engine {
public:
    static constexpr int N = 1 << 17, M = N - 1, NM = 512;
    Params p;
    bool held[128] = {};

    void prepare(double sampleRate) {
        sr = sampleRate;
        maxP = (int)(sr / 65.0) + 1;
        latency = maxP * 5;
        for (int c = 0; c < 2; ++c) { in[c].assign(N, 0); acc[c].assign(N, 0); }
        mono.assign(N, 0); wsum.assign(N, 0);
        diff.assign(maxP + 2, 0);
        reset();
    }
    void reset() {
        for (int c = 0; c < 2; ++c) { std::fill(in[c].begin(), in[c].end(), 0.f); std::fill(acc[c].begin(), acc[c].end(), 0.f); }
        std::fill(mono.begin(), mono.end(), 0.f); std::fill(wsum.begin(), wsum.end(), 0.f);
        now = 0; synth = 0; lastPitchAt = -100000; count = 0;
        period = sr * 0.005; voiced = false; corr = 0; slow = 0; target = -1; heldTime = 0;
        marks[0] = Mark{ 0.0, sr * 0.005, 1.0, false }; count = 1;
    }
    int getLatency() const { return latency; }
    Frame frame() const { return cur; }

    // process one stereo sample
    void tick(float& l, float& r) {
        const int w = (int)(now & M);
        in[0][w] = l; in[1][w] = r; mono[w] = 0.5f * (l + r);

        while (marks[(count - 1) % NM].pos + 2.5 * maxP < (double)now) addMark();
        while (synth - maxP <= (double)(now - latency)) addGrain();

        const int64_t t = now - latency;
        float outL = 0, outR = 0;
        if (t >= 0) {
            const int i = (int)(t & M);
            const float norm = 1.f / std::max(1.f, wsum[i]);
            const float mix = p.mix * 0.01f, g = std::pow(10.f, p.gainDb / 20.f);
            outL = (in[0][i] + (acc[0][i] * norm - in[0][i]) * mix) * g;
            outR = (in[1][i] + (acc[1][i] * norm - in[1][i]) * mix) * g;
            acc[0][i] = acc[1][i] = wsum[i] = 0;
        }
        l = outL; r = outR;
        ++now;
    }

private:
    struct Mark { double pos, period, ratio; bool voiced; };
    double sr = 48000, synth = 0, period = 240, corr = 0, slow = 0, heldTime = 0;
    int maxP = 739, latency = 3695, target = -1;
    int64_t now = 0, lastPitchAt = 0, count = 0;
    bool voiced = false;
    Mark marks[NM];
    std::vector<float> in[2], acc[2], mono, wsum, diff;
    Frame cur;

    float at(const std::vector<float>& b, int64_t i) const { return i < 0 ? 0.f : b[(size_t)(i & M)]; }
    float read(const std::vector<float>& b, double pos) const {   // cubic (Hermite)
        const int64_t i = (int64_t)std::floor(pos);
        const float f = (float)(pos - (double)i);
        const float a = at(b, i - 1), bb = at(b, i), c = at(b, i + 1), d = at(b, i + 2);
        return bb + 0.5f * f * (c - a + f * (2 * a - 5 * bb + 4 * c - d + f * (3 * (bb - c) + d - a)));
    }

    // YIN around 'centre'; returns period in samples or 0 when unvoiced
    double detect(int64_t centre) {
        const double lo = p.range == 0 ? 65 : p.range == 1 ? 80 : 130;
        const double hi = p.range == 0 ? 500 : p.range == 1 ? 900 : 1400;
        const int tMin = std::max(8, (int)(sr / hi)), tMax = std::min(maxP, (int)(sr / lo));
        const int W = tMax;
        const int64_t start = centre - W;
        double energy = 0;
        for (int j = 0; j < 2 * W; ++j) { const float v = at(mono, start + j); energy += v * v; }
        if (std::sqrt(energy / (2 * W)) < 0.002) return 0;
        double running = 0;
        diff[0] = 1;
        for (int tau = 1; tau <= tMax; ++tau) {
            float d = 0;
            for (int j = 0; j < W; j += 2) {
                const float e = at(mono, start + j) - at(mono, start + j + tau);
                d += e * e;
            }
            running += d;
            diff[tau] = running > 0 ? (float)(d * tau / running) : 1.f;
        }
        int best = -1;
        for (int tau = tMin; tau < tMax; ++tau)
            if (diff[tau] < 0.15f) {
                while (tau + 1 < tMax && diff[tau + 1] < diff[tau]) ++tau;
                best = tau; break;
            }
        if (best < 0) {
            best = (int)(std::min_element(diff.begin() + tMin, diff.begin() + tMax) - diff.begin());
            if (diff[best] > 0.3f) return 0;
        }
        const float a = diff[best - 1], b = diff[best], c = diff[best + 1];
        const float den = a - 2 * b + c;
        return best + (std::fabs(den) > 1e-9f ? std::clamp(0.5f * (a - c) / den, -0.5f, 0.5f) : 0.f);
    }

    int nearestAllowed(double note) const {
        const int base = (int)std::floor(note);
        int best = -1; double dist = 1e9;
        for (int n = base - 12; n <= base + 13; ++n) {
            const int deg = (((n - p.key) % 12) + 12) % 12;
            if (!(p.scaleMask & (1 << deg))) continue;
            const double d = std::fabs(n - note);
            if (d < dist) { dist = d; best = n; }
        }
        return best;
    }
    int midiTarget(double note) const {     // nearest held key, any octave
        int best = -1; double dist = 1e9;
        for (int k = 0; k < 128; ++k) {
            if (!held[k]) continue;
            const double n = k + 12.0 * std::round((note - k) / 12.0);
            const double d = std::fabs(n - note);
            if (d < dist) { dist = d; best = (int)n; }
        }
        return best;
    }

    void addMark() {
        const Mark prev = marks[(count - 1) % NM];
        const int64_t where = (int64_t)(prev.pos + prev.period);
        if (where - lastPitchAt >= 192) {
            const double t = detect(where);
            voiced = t > 0;
            if (voiced) period = t;
            lastPitchAt = where;
        }
        Mark m{ prev.pos + (voiced ? period : sr * 0.005), voiced ? period : sr * 0.005, 1.0, voiced };

        if (voiced && prev.voiced) {   // align with the previous cycle
            const int half = (int)(period / 2), reach = std::max(2, (int)(period / 8));
            const int64_t a = (int64_t)std::llround(prev.pos), b = (int64_t)std::llround(m.pos);
            double bestC = -2, c3[3] = {}; int bestD = 0;
            auto score = [&](int d) {
                double xy = 0, xx = 1e-12, yy = 1e-12;
                for (int j = -half; j <= half; ++j) {
                    const double x = at(mono, a + j), y = at(mono, b + d + j);
                    xy += x * y; xx += x * x; yy += y * y;
                }
                return xy / std::sqrt(xx * yy);
            };
            for (int d = -reach; d <= reach; ++d) { const double c = score(d); if (c > bestC) { bestC = c; bestD = d; } }
            if (bestC > 0.3) {
                for (int k = 0; k < 3; ++k) c3[k] = score(bestD + k - 1);
                const double den = c3[0] - 2 * c3[1] + c3[2];
                const double frac = std::fabs(den) > 1e-12 ? std::clamp(0.5 * (c3[0] - c3[2]) / den, -0.5, 0.5) : 0.0;
                m.pos = prev.pos + (double)(b - a) + bestD + frac;
            }
        }
        correct(m, (m.pos - prev.pos) / sr);
        marks[count % NM] = m; ++count;
    }

    void correct(Mark& m, double dt) {
        if (!m.voiced) { target = -1; heldTime = 0; cur = Frame{}; return; }
        const double note = 69.0 + 12.0 * std::log2(sr / m.period / p.refA4);
        if (target < 0 || std::fabs(note - slow) > 1.5) { slow = note; }
        slow += (note - slow) * (1.0 - std::exp(-dt / 0.12));

        int want = p.midiMode ? midiTarget(slow) : -1;
        const bool fromMidi = want >= 0;
        if (!fromMidi) want = nearestAllowed(slow);
        if (want < 0) want = (int)std::lround(note);
        if (!fromMidi && target >= 0 && want != target && std::fabs(slow - target) - std::fabs(slow - want) < 0.15) {
            const int deg = (((target - p.key) % 12) + 12) % 12;
            if (p.scaleMask & (1 << deg)) want = target;   // hysteresis against flutter
        }
        if (want != target) { target = want; heldTime = 0; } else heldTime += dt;

        const double keep = p.vibrato * 0.01;
        const double reference = slow * keep + note * (1.0 - keep);
        double need = target - reference;
        if (p.flex > 0 && !fromMidi) {   // leave notes that are far from the scale alone
            const double off = std::fabs(need), width = 1.0 - 0.009 * p.flex;
            if (off > width) need *= std::max(0.0, 1.0 - (off - width) * 3.0);
        }
        need *= p.amount * 0.01;
        double tau = p.retuneMs * 0.001;
        if (heldTime > 0.25) tau += p.humanize * 0.004;
        corr += (need - corr) * (tau < 0.0005 ? 1.0 : 1.0 - std::exp(-dt / tau));

        const double shift = std::clamp(corr + p.transpose + p.detune * 0.01, -24.0, 24.0);
        m.ratio = std::pow(2.0, shift / 12.0);
        cur.in = (float)note; cur.out = (float)(note + shift);
    }

    void addGrain() {
        // nearest analysis mark
        int64_t k = count - 1;
        const int64_t oldest = std::max<int64_t>(0, count - NM + 1);
        while (k > oldest && marks[(k - 1) % NM].pos >= synth) --k;
        if (k > oldest && synth - marks[(k - 1) % NM].pos < marks[k % NM].pos - synth) --k;
        const Mark m = marks[k % NM];

        const double f = std::pow(2.0, p.formant / 12.0);
        const double step = m.period / m.ratio;
        double half = m.period, centre = m.pos, rate = f;
        if (!m.voiced) { centre = synth; rate = 1.0; }
        else half = std::max(m.period / std::max(1.0, f), 0.6 * step);
        half = std::min(half, (double)maxP);

        const int64_t from = (int64_t)std::ceil(synth - half), to = (int64_t)std::floor(synth + half);
        for (int64_t i = std::max<int64_t>(0, from); i <= to; ++i) {
            const double x = (double)i - synth;
            const float win = (float)(0.5 + 0.5 * std::cos(3.14159265358979 * x / half));
            const double src = centre + x * rate;
            const size_t j = (size_t)(i & M);
            acc[0][j] += win * read(in[0], src);
            acc[1][j] += win * read(in[1], src);
            wsum[j] += win;
        }
        synth += step;
    }
};
}

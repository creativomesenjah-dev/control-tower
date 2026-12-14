// SirenDSP.h — sirena de dub "física" con su propio delay tipo PT2399. Sin dependencias de JUCE.
//
// Calibrada contra grabaciones de una sirena física (dic. 2026):
//  - Oscilador: cuadrada simétrica y brillante (sólo armónicos impares, con fuerza hasta ~6 kHz).
//  - WOOP: el LFO es la curva de carga/descarga del capacitor de un 555: subida rápida que se frena
//    (~0,25 s), un instante arriba y bajada más lenta (~0,4 s). Ciclo de 0,69 s, ~7,6 semitonos,
//    la misma proporción en grave y en agudo. Se toca con la forma medida, ciclo por ciclo.
//  - TRINO: ~6 Hz, ~3 semitonos. DOS TONOS: cuadrado de ~7 Hz entre dos notas. FIJO: sin LFO.
//  - PITCH continuo de ~110 Hz a ~2,3 kHz.
//  - Al soltar: el tono queda donde estaba y el volumen baja ~20 dB en ~60 ms.
//  - Delay (PT2399): 80-350 ms (medido 0,10-0,30 s), repeticiones hasta casi dispararse, eco oscuro
//    sin graves, algo de ruido del chip; al mover el tiempo los ecos cambian de pitch (el "zip").
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ct
{

constexpr int kNumSirenPresets = 4;       // modos que se disparan: WOOP, TRINO, DOS TONOS, FIJO

inline const char* sirenTriggerName (int i)
{
    static const char* n[kNumSirenPresets] = { "WOOP", "TRINO", "DOS TONOS", "FIJO" };
    return n[std::clamp (i, 0, kNumSirenPresets - 1)];
}

struct SirenParams
{
    float pitchHz   = 320.0f;   // tono de arriba del woop / del trino / tono fijo
    float rate01    = 0.5f;     // 0,5 = velocidad medida; 0 = x0,35; 1 = x2,8
    float delayMs   = 290.0f;   // 80 .. 350
    float feedback  = 0.45f;    // 0 .. 1,05
    float mix       = 0.6f;     // nivel de los ecos
};

class Siren
{
public:
    static constexpr float kMinDelayMs = 80.0f, kMaxDelayMs = 350.0f;

    void prepare (double sampleRate)
    {
        sr = (float) sampleRate;
        size_t size = 1;
        while (size < (size_t) (sr * (kMaxDelayMs + 20.0f) * 0.001f)) size <<= 1;
        buf.assign (size, 0.0f);
        mask = size - 1;
        w = 0;
        delay = targetDelay = p.delayMs * 0.001f * sr;
        reset();
    }

    void reset()
    {
        std::fill (buf.begin(), buf.end(), 0.0f);
        phase = lfo = amp = 0.0f;
        held = active = false;
        logf = std::log2 (p.pitchHz);
        oscLp = dl1 = dl2 = hpY = hpX = 0.0f;
        tailEnv = 0.0f;
        killGain = 1.0f; killing = false;
    }

    void setParams (const SirenParams& np)
    {
        p = np;
        // en silencio el tiempo se acomoda directo (el "zip" sólo pasa con ecos sonando)
        if (! active) delay = targetDelay = std::clamp (p.delayMs, kMinDelayMs, kMaxDelayMs) * 0.001f * sr;
    }

    void noteOn (int mode)
    {
        const bool wasSilent = ! held && amp < 0.01f;
        current = std::clamp (mode, 0, kNumSirenPresets - 1);
        held = active = true;
        if (wasSilent) { lfo = 0.0f; logf = std::log2 (std::max (20.0f, p.pitchHz)) + shape() / 12.0f; }
    }
    void noteOff() { held = false; }

    // corta los ecos que quedan sonando (rápido, sin click)
    void killEchoes() { killing = true; }

    bool isHeld() const   { return held; }
    bool isActive() const { return active; }      // sonando o con ecos todavía audibles
    int  getPreset() const { return current; }

    bool process (float* out, int n, float level)
    {
        if (! active) return false;
        const float dt = 1.0f / sr;
        const float rate = std::exp2 ((std::clamp (p.rate01, 0.0f, 1.0f) - 0.5f) * 3.0f);
        static const float baseHz[kNumSirenPresets] = { 1.45f, 6.0f, 7.0f, 0.0f };
        const float lfoHz = baseHz[current] * rate;
        const float attack = dt / 0.003f, release = std::exp (-dt / 0.022f);
        const float glide = 1.0f - std::exp (-dt / 0.0015f);
        const float oscA = 1.0f - std::exp (-2.0f * 3.14159265f * 9000.0f * dt);
        const float dlA = 1.0f - std::exp (-2.0f * 3.14159265f * 3200.0f * dt);
        const float delayGlide = 1.0f - std::exp (-dt / 0.12f);       // inercia del tiempo: el "zip"
        const float fb = std::clamp (p.feedback, 0.0f, 1.05f);
        targetDelay = std::clamp (p.delayMs, kMinDelayMs, kMaxDelayMs) * 0.001f * sr;
        const float pitchLog = std::log2 (std::clamp (p.pitchHz, 20.0f, 0.4f * sr));
        const float killStep = dt / 0.03f;
        bool loud = false;

        for (int i = 0; i < n; ++i)
        {
            // ---- oscilador
            amp = held ? std::min (1.0f, amp + attack) : amp * release;
            float osc = 0.0f;
            if (amp > 1.0e-4f)
            {
                lfo += lfoHz * dt;
                lfo -= std::floor (lfo);
                const float target = pitchLog + shape() / 12.0f;
                if (held) logf += (target - logf) * glide;     // al soltar, el tono queda donde estaba
                const float inc = std::exp2 (logf) * dt;
                phase += inc;
                if (phase >= 1.0f) phase -= 1.0f;
                float ph2 = phase + 0.5f; if (ph2 >= 1.0f) ph2 -= 1.0f;
                const float sq = (phase < 0.5f ? 1.0f : -1.0f) + polyBlep (phase, inc) - polyBlep (ph2, inc);
                oscLp += oscA * (sq - oscLp);
                osc = 0.30f * oscLp * amp;
            }

            // ---- delay tipo PT2399
            delay += (targetDelay - delay) * delayGlide;
            float rp = (float) (w & mask) - delay;
            if (rp < 0.0f) rp += (float) buf.size();
            const size_t i0 = (size_t) rp & mask;
            const float fr = rp - std::floor (rp);
            float y = buf[i0] + fr * (buf[(i0 + 1) & mask] - buf[i0]);
            dl1 += dlA * (y - dl1); dl2 += dlA * (dl1 - dl2); y = dl2;           // eco oscuro
            const float h = y - hpX + 0.995f * hpY; hpX = y; hpY = h; y = h;       // sin graves
            if (killing)
            {
                killGain -= killStep;
                if (killGain <= 0.0f) { std::fill (buf.begin(), buf.end(), 0.0f); dl1 = dl2 = hpX = hpY = 0.0f; killGain = 1.0f; killing = false; y = 0.0f; }
            }
            const float kg = killing ? killGain : 1.0f;
            float in = osc + fb * y * kg;
            in = std::tanh (1.4f * in) * (1.0f / 1.4f) + noise() * 0.0012f * std::min (1.0f, tailEnv * 20.0f);
            if (! std::isfinite (in)) in = 0.0f;
            buf[w & mask] = in;
            ++w;

            const float o = osc + p.mix * y * kg;
            tailEnv = std::max (std::abs (o), tailEnv * 0.99995f);
            out[i] += o * level;
            if (tailEnv > 1.0e-4f) loud = true;
        }
        if (! held && amp <= 1.0e-4f && ! loud)
        {
            active = false;
            std::fill (buf.begin(), buf.end(), 0.0f);
            dl1 = dl2 = hpX = hpY = 0.0f;
        }
        return true;
    }

    float getCurrentDelayMs() const { return delay / sr * 1000.0f; }

private:
    // un ciclo de WOOP medido en la grabación: semitonos bajo el pico, 41 puntos, arranca en el mínimo
    static constexpr float kWoop[41] = {
        -7.61f, -6.47f, -5.51f, -4.49f, -3.74f, -3.05f, -2.54f, -2.12f, -1.77f, -1.52f, -1.29f,
        -1.09f, -0.90f, -0.73f, -0.58f, -0.40f, -0.28f, -0.22f, -0.19f, -0.18f, -0.21f, -0.31f,
        -0.49f, -0.66f, -0.88f, -1.21f, -1.60f, -1.99f, -2.44f, -2.87f, -3.30f, -3.74f, -4.19f,
        -4.50f, -4.80f, -5.10f, -5.40f, -5.75f, -6.10f, -6.55f, -7.61f };

    float shape() const
    {
        switch (current)
        {
            case 0:  // WOOP
            {
                const float x = lfo * 40.0f;
                const int i = std::min ((int) x, 39);
                const float f = x - (float) i;
                return kWoop[i] + f * (kWoop[i + 1] - kWoop[i]);
            }
            case 1:  // TRINO: el mismo capacitor, más rápido y menos profundo
            {
                const float x = lfo * 40.0f;
                const int i = std::min ((int) x, 39);
                const float f = x - (float) i;
                return (kWoop[i] + f * (kWoop[i + 1] - kWoop[i])) * (3.0f / 7.61f);
            }
            case 2:  return lfo < 0.5f ? -1.3f : 0.0f;   // DOS TONOS
            default: return 0.0f;                        // FIJO
        }
    }

    static float polyBlep (float t, float dt)
    {
        if (t < dt)        { t /= dt; return t + t - t * t - 1.0f; }
        if (t > 1.0f - dt) { t = (t - 1.0f) / dt; return t * t + t + t + 1.0f; }
        return 0.0f;
    }
    float noise() { rng = rng * 1664525u + 1013904223u; return (float) (rng >> 8) / 8388608.0f - 1.0f; }

    SirenParams p;
    float sr = 48000.0f;
    std::vector<float> buf;
    size_t mask = 0;
    uint64_t w = 0;
    float delay = 0.0f, targetDelay = 0.0f;
    float phase = 0.0f, lfo = 0.0f, amp = 0.0f, logf = 8.3f;
    float oscLp = 0.0f, dl1 = 0.0f, dl2 = 0.0f, hpX = 0.0f, hpY = 0.0f, tailEnv = 0.0f;
    float killGain = 1.0f;
    bool killing = false;
    int current = 0;
    uint32_t rng = 4242u;
    bool held = false, active = false;
};

} // namespace ct

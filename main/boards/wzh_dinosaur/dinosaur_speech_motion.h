#ifndef WZH_DINOSAUR_SPEECH_MOTION_H_
#define WZH_DINOSAUR_SPEECH_MOTION_H_

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

#include "wzh_speech_intent.h"

namespace wzh_dino {
class SpeechMotion {
public:
    int64_t reply_id() const { return reply_id_; }

    void BeginReply(int64_t id, uint32_t random) {
        if (id == reply_id_)
            return;
        // Draw all four distinct openings before refilling, including across
        // quiet pauses and conversation resets. Avoid repeats at the boundary.
        if (!remaining_)
            remaining_ = 0xf;
        unsigned choices = remaining_;
        if (reply_id_)
            choices &= ~(1U << variant_);
        unsigned pick = random % __builtin_popcount(choices);
        for (unsigned i = 0; i < kOrder.size(); ++i) {
            if ((choices & (1U << i)) && pick-- == 0) {
                variant_ = i;
                break;
            }
        }
        remaining_ &= ~(1U << variant_);
        reply_id_ = id;
        phrase_ = step_ = phrase_ms_ = 0;
        side_ = (random >> 8) & 1U ? -1.f : 1.f;
        phrase_level_ = accent_ = 0.f;
        onset_latched_ = accented_ = false;
    }

    std::array<float, 5> Update(uint32_t now_ms, float level, float attack,
                                wzh::SpeechIntent intent, bool listening = false) {
        const float signal = std::isfinite(level) ? std::max(0.f, level - .012f) : 0.f;
        // Give quiet speech usable travel without flattening medium and strong speech.
        const float energy = std::sqrt(signal / (signal + .075f));
        if (!active_ && energy == 0.f)
            return {};

        const uint32_t elapsed_ms = active_ ? now_ms - last_ms_ : 20;
        const float dt = std::min<uint32_t>(elapsed_ms, 40) / 1000.f;
        last_ms_ = now_ms;
        active_ = true;
        if (elapsed_ms > 200) {
            // Avoid catching up missed servo updates in one command.
            accent_ = 0.f;
        }
        bool new_accent = false;
        accent_ *= std::exp(-14.f * dt);
        if (!std::isfinite(attack) || attack < .08f || energy < .15f) {
            onset_latched_ = false;
        } else if (!onset_latched_ && attack >= .14f) {
            onset_latched_ = true;
            if (!accented_ || now_ms - last_accent_ms_ >= 140) {
                accent_ = std::clamp(attack * 1.75f + .12f, 0.f, 1.f);
                last_accent_ms_ = now_ms;
                accented_ = new_accent = true;
            }
        }

        // Advance through held poses on audible speech time. A syllable can
        // accent the lift, but cannot interrupt a sweep or redirect the gaze.
        Pose target{};
        if (listening) {
            phrase_ms_ = 0;
            phrase_ = step_ = 0;
            target = kListening;
            for (float& angle : target)
                angle *= energy;
        } else if (energy > 0.f) {
            const unsigned intent_index = static_cast<unsigned>(intent);
            const auto& style = kStyles[intent_index < kStyles.size() ? intent_index : 0];
            const Step& step = phrase_ == 0 ? kPhrase[kOrder[variant_][step_]]
                                            : kContinuations[phrase_ - 1][step_];
            if (phrase_level_ == 0.f)
                phrase_level_ = signal;
            const float contour = std::clamp((signal - phrase_level_) /
                                                 (.025f + phrase_level_),
                                             -1.f, 1.f);
            phrase_level_ += (signal - phrase_level_) * (1.f - std::exp(-3.f * dt));
            const float size = style.size * (.83f + .17f * energy);
            for (unsigned axis = 0; axis < target.size(); ++axis) {
                const bool lateral = axis == 1 || axis == 2 || axis == 4;
                target[axis] = (step.pose[axis] * (lateral ? side_ : 1.f) +
                                style.bias[axis]) * (axis == 2 ? style.size : size);
            }
            target[0] -= (accent_ * 6.f + contour * 8.f) * size;
            target[3] += (accent_ * 9.f + contour * 10.f) * size;
            phrase_ms_ += std::min<uint32_t>(elapsed_ms, 40);
            if (phrase_ms_ >= step.duration_ms ||
                (new_accent && phrase_ms_ >= step.duration_ms * 4 / 5)) {
                phrase_ms_ = 0;
                if (++step_ == kPhrase.size()) {
                    step_ = 0;
                    side_ = -side_;
                    if (phrase_ != 0)
                        phrase_ = 3 - phrase_;
                    else if (intent == wzh::SpeechIntent::kQuestion ||
                             intent == wzh::SpeechIntent::kStory)
                        phrase_ = 2;
                    else if (intent == wzh::SpeechIntent::kJoy ||
                             intent == wzh::SpeechIntent::kGreeting)
                        phrase_ = 1;
                    else
                        phrase_ = 1 + (variant_ & 1U);
                }
            }
        }
        // Ramp the reference at servo speed, then round both ends of each
        // sweep. Both filters retain their position across accents and turns.
        const float blend = 1.f - std::exp(-17.f * dt);
        const float travel_limit = 125.f * dt;
        bool resting = energy == 0.f;
        for (unsigned axis = 0; axis < offsets_.size(); ++axis) {
            const float goal = std::clamp(target[axis], -kMaximum[axis], kMaximum[axis]);
            ramp_[axis] += std::clamp(goal - ramp_[axis], -travel_limit, travel_limit);
            filtered_[axis] += (ramp_[axis] - filtered_[axis]) * blend;
            offsets_[axis] += (filtered_[axis] - offsets_[axis]) * blend;
            resting &= ramp_[axis] == 0.f && std::abs(filtered_[axis]) < .03f &&
                       std::abs(offsets_[axis]) < .03f;
        }
        if (resting)
            Reset();
        return offsets_;
    }

    bool active() const { return active_; }
    void Reset() {
        offsets_.fill(0.f);
        filtered_.fill(0.f);
        ramp_.fill(0.f);
        active_ = onset_latched_ = accented_ = false;
        phrase_level_ = accent_ = 0.f;
    }

private:
    using Pose = std::array<float, 5>;
    struct Step {
        Pose pose;  // Offsets from the neutral pose, in logical degrees.
        uint32_t duration_ms;
    };
    struct Style {
        float size;
        Pose bias;
    };

    // Neck tilt, neck lean, head yaw, tail height and tail yaw. The first
    // pose lifts the neck and tail; the head turns during the next tail sweep.
    inline static constexpr std::array<Step, 4> kPhrase{{
        {{{-66, 23, 12, 74, -63}}, 790},
        {{{-40, 38, 49, 54, 69}}, 1180},
        {{{-7, 18, 49, 13, -59}}, 1120},
        {{{-49, -31, -36, 62, 58}}, 1040},
    }};
    // After the opening, let the head hold its focus through a tail sweep.
    // The other contour leans in, looks around, then slowly stretches upright.
    inline static constexpr Step kContinuations[2][4] = {
        {{{-60, 28, 20, 72, -22}, 840},
         {{-60, 35, 20, 78, 68}, 1120},
         {{-19, 10, -34, 34, 44}, 880},
         {{-45, -34, -34, 60, -64}, 1120}},
        {{{-12, 37, 52, 21, 48}, 900},
         {{-28, 37, 52, 56, -64}, 1180},
         {{-65, -12, 4, 77, -46}, 980},
         {{-46, -34, -44, 39, 57}, 1100}},
    };
    inline static constexpr std::array<std::array<unsigned, 4>, 4> kOrder{{
        {{0, 1, 2, 3}}, {{1, 0, 3, 2}}, {{2, 3, 1, 0}}, {{3, 2, 0, 1}},
    }};
    inline static constexpr std::array<Style, 7> kStyles{{
        {1.f, {}},                          // Neutral
        {1.f, {-3, 3, 4, 5, 0}},           // Greeting
        {1.05f, {-2, 2, 4, 8, 0}},         // Joy
        {.62f, {31, 0, -3, -25, 0}},       // Comfort
        {.94f, {-5, 6, 12, -7, 0}},        // Question
        {.95f, {2, -4, -9, 3, 0}},         // Story
        {.42f, {36, 0, -3, -30, 0}},       // Sleep
    }};
    inline static constexpr Pose kListening{-7, 6, 4, 3, 0};
    inline static constexpr Pose kMaximum{69, 43, 60, 83, 70};
    int64_t reply_id_ = 0;
    unsigned remaining_ = 0, variant_ = 0;
    float phrase_level_ = 0.f;
    uint32_t phrase_ms_ = 0;
    unsigned phrase_ = 0, step_ = 0;
    float side_ = 1.f;

    Pose ramp_{}, filtered_{}, offsets_{};
    uint32_t last_ms_ = 0, last_accent_ms_ = 0;
    float accent_ = 0;
    bool active_ = false, accented_ = false, onset_latched_ = false;
};
}  // namespace wzh_dino
#endif

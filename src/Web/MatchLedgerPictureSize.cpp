#include "Web/MatchLedgerPictureSize.h"

#include <emscripten/emscripten.h>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <iterator>

#include "Product/MatchLedgerQuality.h"

namespace MatchLedger::Web {
    namespace {
        constexpr int Scales[] = {100, 70, 50};
        constexpr float SlowFrame = 1.0f / 45.0f;
        constexpr float WindowSeconds = 2.0f;
        // A longer gap is a page that was hidden, not a slow frame.
        constexpr float LongestFrame = 1.0f;

        // The size found, kept while the tab is open: the next replay then doesn't begin by stuttering.
        EM_JS(int, KeptStep, (), {
            try {
                return Number(sessionStorage.getItem('wolper-picture-size')) || 0;
            } catch (error) {
                return 0;
            }
        });

        EM_JS(void, KeepStep, (int step), {
            try {
                sessionStorage.setItem('wolper-picture-size', step);
            } catch (error) {
            }
        });

        class PictureSize {
        public:
            PictureSize() {
                Use(std::clamp(KeptStep(), 0, SmallestStep));
            }

            void Follow(float frameSeconds) {
                if (settled_) return;
                if (frameSeconds > LongestFrame) {
                    seconds_ = 0.0f;
                    frames_ = 0;
                    return;
                }
                seconds_ += frameSeconds;
                ++frames_;
                if (seconds_ < WindowSeconds) return;
                Judge(seconds_ / static_cast<float>(frames_));
                seconds_ = 0.0f;
                frames_ = 0;
            }

        private:
            static constexpr int SmallestStep = static_cast<int>(std::size(Scales)) - 1;

            void Judge(float average) {
                // The first window after a change also holds the making of the new picture.
                if (justChanged_) {
                    justChanged_ = false;
                    return;
                }
                // Where the processor or the browser holds the frames back, a smaller picture gains nothing.
                if (before_ > 0.0f && average > before_ * 0.9f) {
                    Use(step_ - 1);
                    KeepStep(step_);
                    settled_ = true;
                    return;
                }
                before_ = 0.0f;
                slowWindows_ = average > SlowFrame ? slowWindows_ + 1 : 0;
                if (slowWindows_ < 2 || step_ == SmallestStep) return;
                before_ = average;
                slowWindows_ = 0;
                Use(step_ + 1);
                KeepStep(step_);
                std::printf("Picture drawn at %d%% size, as frames took %.0f ms\n", Scales[step_], average * 1000.0f);
            }

            void Use(int step) {
                step_ = step;
                justChanged_ = true;
                Quality::SetMostRenderScale(Scales[step]);
            }

            float seconds_ = 0.0f;
            int frames_ = 0;
            int step_ = 0;
            int slowWindows_ = 0;
            float before_ = 0.0f; // The average frame before the last step down, until that step has been judged.
            bool justChanged_ = false;
            bool settled_ = false;
        };
    } // namespace

    void FollowFrameRate(float frameSeconds) {
        static PictureSize size;
        size.Follow(frameSeconds);
    }
} // namespace MatchLedger::Web

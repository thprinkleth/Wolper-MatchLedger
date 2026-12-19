#include "Model/MatchLedgerPlayDirector.h"

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <initializer_list>
#include <map>

namespace MatchLedger::PlayDirector {
    namespace {

        struct Timing {
            double eyesBeforeKill;
            double eyesAfterKill;
            double shortestShot;
            double shortestEndShot;
            double longestMove;
        };

        constexpr Timing Energetic{1.8, 0.8, 1.8, 1.0, 4.0};
        constexpr Timing Calm{2.6, 1.0, 2.6, 1.6, 5.5};

        // An outside shot whose move is chosen once the eyes and the other shots are in place.
        constexpr Shot Open = Shot::Orbit;

        constexpr double RunEnough = 0.6;
        constexpr double UltimateBefore = 0.8;
        constexpr double UltimateShot = 1.6;
        constexpr double DuelGap = 1.5;
        constexpr double ShortestDuel = 0.8;
        constexpr double DuelBefore = 0.4;
        constexpr double DuelAfter = 0.6;

        struct Span {
            double from = 0.0;
            double to = 0.0;
            Shot shot = Open;
            int opponent = 0;
        };

        void Paint(std::vector<Span>& line, const Span& paint, bool overOpenOnly) {
            std::vector<Span> painted;
            painted.reserve(line.size() + 2);
            for (const Span& span : line) {
                const double from = (std::max)(span.from, paint.from);
                const double to = (std::min)(span.to, paint.to);
                if (to <= from || (overOpenOnly && span.shot != Open)) {
                    painted.push_back(span);
                    continue;
                }
                if (span.from < from) painted.push_back({span.from, from, span.shot, span.opponent});
                painted.push_back({from, to, paint.shot, paint.opponent});
                if (span.to > to) painted.push_back({to, span.to, span.shot, span.opponent});
            }
            line = std::move(painted);
        }

        void Merge(std::vector<Span>& line) {
            std::vector<Span> merged;
            for (const Span& span : line) {
                if (!merged.empty() && merged.back().shot == span.shot && merged.back().opponent == span.opponent) {
                    merged.back().to = span.to;
                } else {
                    merged.push_back(span);
                }
            }
            line = std::move(merged);
        }

        std::vector<Span> Duels(const std::vector<Hit>& hits) {
            std::map<int, std::vector<double>> byOpponent;
            for (const Hit& hit : hits) {
                if (hit.target) byOpponent[hit.target].push_back(hit.at);
            }

            std::vector<Span> duels;
            for (auto& [opponent, times] : byOpponent) {
                std::sort(times.begin(), times.end());
                std::size_t first = 0;
                for (std::size_t i = 1; i <= times.size(); ++i) {
                    if (i < times.size() && times[i] - times[i - 1] <= DuelGap) continue;
                    if (times[i - 1] - times[first] >= ShortestDuel) {
                        duels.push_back({times[first] - DuelBefore, times[i - 1] + DuelAfter, Shot::Duel, opponent});
                    }
                    first = i;
                }
            }

            std::sort(duels.begin(), duels.end(), [](const Span& a, const Span& b) { return a.to - a.from > b.to - b.from; });
            return duels;
        }

        std::vector<Span> Shots(const Moments& m, double start, double end, const Timing& timing) {
            std::vector<Span> line{{start, end, Open}};
            for (const Span& duel : Duels(m.hits)) {
                Paint(line, duel, true);
            }
            for (const double ultimate : m.ultimates) {
                Paint(line, {ultimate - UltimateBefore, ultimate + UltimateShot, Shot::Front}, false);
            }
            for (const double kill : m.kills) {
                Paint(line, {kill - timing.eyesBeforeKill, kill + timing.eyesAfterKill, Shot::Eyes}, false);
            }
            Merge(line);

            // Fold short non-eye shots into adjacent non-eye shots (the open shot yields first, then shortest).
            const auto length = [](const Span& span) { return span.to - span.from; };
            const auto outside = [&line](std::size_t i) { return i < line.size() && line[i].shot != Shot::Eyes ? &line[i] : nullptr; };
            const auto sooner = [&length](const Span& a, const Span& b) { return a.shot != b.shot && (a.shot == Open || b.shot == Open) ? a.shot == Open : length(a) < length(b); };

            for (;;) {
                std::size_t next = line.size();
                for (std::size_t i = 0; i < line.size(); ++i) {
                    const bool joins = outside(i) && length(line[i]) < timing.shortestShot && ((i > 0 && outside(i - 1)) || outside(i + 1));
                    if (joins && (next == line.size() || sooner(line[i], line[next]))) next = i;
                }
                if (next == line.size()) break;

                const Span* before = next > 0 ? outside(next - 1) : nullptr;
                const Span* after = outside(next + 1);
                const Span& kept = !before || (after && sooner(*before, *after)) ? *after : *before;
                line[next].shot = kept.shot;
                line[next].opponent = kept.opponent;
                Merge(line);
            }

            // Remaining isolated short non-eye shots stay in Eyes.
            for (std::size_t i = 0; i < line.size() && line.size() > 1; ++i) {
                Span& span = line[i];
                const bool isEdge = i == 0 || i + 1 == line.size();
                if (span.shot == Shot::Eyes || span.to - span.from >= (isEdge ? timing.shortestEndShot : timing.shortestShot)) continue;
                span.shot = Shot::Eyes;
                span.opponent = 0;
            }
            Merge(line);
            return line;
        }

        double RunShare(const std::vector<Stretch>& runs, double from, double to) {
            double ran = 0;
            for (const Stretch& run : runs)
                ran += (std::max)(0.0, (std::min)(run.to, to) - (std::max)(run.from, from));
            return to > from ? ran / (to - from) : 0;
        }

        // Each open shot gets its move from what comes either side of it, a long one split into a few, never the same
        // move twice running and the least used first, so a play doesn't repeat itself.
        void Stage(std::vector<Span>& line, const std::vector<Stretch>& runs, const Timing& timing) {
            std::array<int, static_cast<std::size_t>(Shot::Front) + 1> used{};
            Shot last = Shot::Eyes;
            const auto pick = [&used, &last](std::initializer_list<Shot> choices) {
                Shot chosen = *choices.begin();
                int fewest = INT_MAX;
                for (const Shot choice : choices) {
                    const int uses = used[static_cast<std::size_t>(choice)];
                    if (choice != last && uses < fewest) {
                        chosen = choice;
                        fewest = uses;
                    }
                }
                ++used[static_cast<std::size_t>(chosen)];
                return last = chosen;
            };

            std::vector<Span> staged;
            for (std::size_t i = 0; i < line.size(); ++i) {
                const Span& span = line[i];
                if (span.shot != Open) {
                    staged.push_back(span);
                    if (span.shot != Shot::Eyes) last = span.shot;
                    continue;
                }

                const bool afterEyes = i > 0 && line[i - 1].shot == Shot::Eyes;
                const bool beforeEyes = i + 1 < line.size() && line[i + 1].shot == Shot::Eyes;
                const int parts = (std::max)(1, static_cast<int>(std::ceil((span.to - span.from) / timing.longestMove)));
                const double each = (span.to - span.from) / parts;
                for (int part = 0; part < parts; ++part) {
                    const double from = span.from + each * part;
                    const double to = part + 1 == parts ? span.to : from + each;
                    const bool leavesEyes = part == 0 && afterEyes;
                    const bool goesIntoEyes = part + 1 == parts && beforeEyes;
                    Shot shot = Open;
                    if (RunShare(runs, from, to) >= RunEnough) {
                        shot = pick({Shot::Track, Shot::Orbit});
                    } else if (leavesEyes && goesIntoEyes) {
                        shot = pick({Shot::FlyBy, Shot::Crane, Shot::Orbit});
                    } else if (goesIntoEyes) {
                        shot = pick({Shot::PushIn, Shot::Crane, Shot::Orbit});
                    } else if (leavesEyes) {
                        shot = pick({Shot::PullOut, Shot::Crane, Shot::FlyBy});
                    } else {
                        shot = pick({Shot::Orbit, Shot::Crane, Shot::FlyBy});
                    }
                    staged.push_back({from, to, shot, 0});
                }
            }
            line = std::move(staged);
        }

    } // namespace

    const Cut& Plan::CutAt(double clock) const {
        const auto after = std::upper_bound(cuts.begin(), cuts.end(), clock, [](double at, const Cut& cut) { return at < cut.at; });
        return after == cuts.begin() ? cuts.front() : after[-1];
    }

    double Plan::EndOf(std::size_t cut) const {
        return cut + 1 < cuts.size() ? cuts[cut + 1].at : end;
    }

    Plan Make(const Moments& moments, Pace pace) {
        Plan plan;
        plan.start = moments.start;
        plan.end = (std::max)(moments.start, moments.end);
        const Timing& timing = pace == Pace::Calm ? Calm : Energetic;
        std::vector<Span> line = Shots(moments, plan.start, plan.end, timing);
        Stage(line, moments.runs, timing);
        for (const Span& span : line) {
            plan.cuts.push_back({span.from, span.shot, span.opponent});
        }
        return plan;
    }

} // namespace MatchLedger::PlayDirector

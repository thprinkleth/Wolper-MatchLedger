#pragma once

struct ID3D11DeviceContext;

// Where each stage of a fight view frame starts, for the offline rig's CPU and GPU time by stage. Nothing here in the
// product: only a build that defines LEDGER_STAGE_PROBE supplies Mark.
namespace MatchLedger::StageProbe {
#ifdef LEDGER_STAGE_PROBE
    // A null stage ends the frame's record.
    void Mark(ID3D11DeviceContext* context, const char* stage);
#else
    inline void Mark(ID3D11DeviceContext*, const char*) {}
#endif
    // Starts a record at its first stage and ends it when it goes, whichever way the frame's work returns.
    struct Scope {
        Scope(ID3D11DeviceContext* context, const char* stage) : context_(context) {
            Mark(context, stage);
        }

        ~Scope() {
            Mark(context_, nullptr);
        }

        Scope(const Scope&) = delete;
        Scope& operator=(const Scope&) = delete;

    private:
        ID3D11DeviceContext* context_;
    };
} // namespace MatchLedger::StageProbe

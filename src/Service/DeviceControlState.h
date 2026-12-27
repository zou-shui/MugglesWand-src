#pragma once
#include <stdint.h>

// Portable transition policy, also exercised by the native host tests.
namespace DeviceControlPolicy {
struct State {
    bool recognition = true, debug = true, resume_required = false;
    bool transitioning = false, suspended = false;
    uint32_t settings_revision = 1, recognition_revision = 1, revision = 1, epoch = 1;
    int8_t actual = -1, target = -1, previous = -1;
    uint64_t session = 0, ended_session = 0;
    uint32_t session_settings_revision = 0, ended_epoch = 0;
    bool previous_pause = false;

    void touch() { if (++revision == 0) ++revision; }
    void request(int8_t mode) {
        target = mode; transitioning = true;
        if (++epoch == 0) ++epoch;
        touch();
    }
    bool applied(int8_t mode, uint32_t token, bool ok) {
        if (token != epoch || mode != target) return false;
        transitioning = false;
        if (ok) actual = mode;
        else { actual = target = -1; resume_required = true; session = 0; }
        touch(); return true;
    }
    bool recognizing() const {
        return recognition && !resume_required && !suspended && !session &&
               !transitioning && actual == 2;
    }
    int8_t base() const { return recognition && !resume_required ? 2 : -1; }
    bool begin(uint64_t id) {
        if (!id || session || suspended || transitioning || actual >= 3) return false;
        previous = actual; previous_pause = resume_required;
        session_settings_revision = recognition_revision;
        session = id; ended_session = 0; resume_required = false;
        request(6); return true;
    }
    bool end(uint64_t id, bool normal) {
        if (!id || session != id) return false;
        session = 0; ended_session = id;
        if (normal) {
            resume_required = previous_pause;
            // A later explicit preference takes precedence over the snapshot.
            int8_t restore = recognition_revision == session_settings_revision
                ? previous : base();
            if (restore == 2 && !recognition) restore = -1;
            request(resume_required ? -1 : restore);
        } else { resume_required = true; request(-1); }
        ended_epoch = epoch; return true;
    }
    void preferences(bool rec, bool dbg) {
        bool rec_changed = recognition != rec;
        recognition = rec; debug = dbg;
        if (++settings_revision == 0) ++settings_revision;
        touch();
        if (rec_changed) {
            if (++recognition_revision == 0) ++recognition_revision;
            resume_required = false;
            if (!session && !suspended && actual != 1) request(base());
        }
    }
    bool resume() {
        if (session || suspended || transitioning || (actual >= 3 && actual <= 5)) return false;
        resume_required = false; request(base()); return true;
    }
    void abort() {
        if (session) { ended_session = session; session = 0; }
        resume_required = true; request(-1); ended_epoch = epoch;
    }
};
}

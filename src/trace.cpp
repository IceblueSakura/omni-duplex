#include "omni/trace.hpp"

#include <cstddef>
#include <locale>
#include <ostream>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <type_traits>

namespace omni {
namespace {

void quoted(std::ostream& out, std::string_view text) {
    constexpr char hex[] = "0123456789abcdef";
    out << '"';
    for (const unsigned char c : text) {
        switch (c) {
        case '"': out << "\\\""; break;
        case '\\': out << "\\\\"; break;
        case '\n': out << "\\n"; break;
        case '\r': out << "\\r"; break;
        case '\t': out << "\\t"; break;
        default:
            if (c < 0x20) out << "\\u00" << hex[c >> 4] << hex[c & 0x0f];
            else out << static_cast<char>(c);
        }
    }
    out << '"';
}

template <class T>
void value(std::ostream& out, const T& v) {
    if constexpr (std::is_enum_v<T>) quoted(out, to_string(v));
    else out << v;
}

template <class T>
void function(std::ostream& out, const std::vector<T>& values) {
    out << "{\"$function\":[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) out << ',';
        out << '[' << i + 1 << ',';
        value(out, values[i]);
        out << ']';
    }
    out << "]}";
}

void publication(std::ostream& out, const Publication& p) {
    out << "{\"id\":" << p.id << ",\"producedEpoch\":" << p.produced_epoch
        << ",\"acceptedEpoch\":" << p.accepted_epoch << '}';
}

void publications(std::ostream& out, const std::vector<Publication>& records) {
    out << '[';
    for (std::size_t i = 0; i < records.size(); ++i) {
        if (i != 0) out << ',';
        publication(out, records[i]);
    }
    out << ']';
}

void job(std::ostream& out, const Job& j) {
    out << "{\"stage\":"; value(out, j.stage);
    out << ",\"id\":" << j.id << ",\"epoch\":" << j.epoch
        << ",\"slot\":" << j.slot << ",\"lease\":" << j.lease << ",\"gate\":";
    value(out, j.gate);
    out << '}';
}

}  // namespace

std::string snapshot_json(const Snapshot& snapshot) {
    if (snapshot.state.rolling) throw std::invalid_argument("TLC snapshots require a finite reference scenario");
    std::ostringstream out;
    out.imbue(std::locale::classic());
    const auto& s = snapshot.state;
    out << "{\"state\":{\"life\":"; value(out, s.life);
    out << ",\"phase\":"; value(out, s.phase);
    out << ",\"epoch\":" << s.epoch << ",\"interrupts\":" << s.interrupts
        << ",\"suspends\":" << s.suspends << ",\"admitted\":" << s.admitted
        << ",\"committed\":" << s.committed;
    out << ",\"input\":"; function(out, s.input);
    out << ",\"chunk\":"; function(out, s.chunk);
    out << ",\"chunkEpoch\":"; function(out, s.chunk_epoch);
    out << ",\"slotState\":"; function(out, s.slot_state);
    out << ",\"slotOwner\":"; function(out, s.slot_owner);
    out << ",\"slotLease\":"; function(out, s.slot_lease);
    out << ",\"jobs\":{\"$set\":[";
    for (std::size_t i = 0; i < s.jobs.size(); ++i) {
        if (i != 0) out << ',';
        job(out, s.jobs[i]);
    }
    out << "]},\"audioQ\":[";
    for (std::size_t i = 0; i < s.audio_q.size(); ++i) {
        if (i != 0) out << ',';
        out << s.audio_q[i];
    }
    out << "],\"renderPending\":" << s.render_pending << ",\"published\":";
    publications(out, s.published);
    out << ",\"rendered\":"; publications(out, s.rendered);
    out << ",\"dispatchCursor\":" << s.dispatch_cursor << ",\"stopReason\":";
    value(out, s.stop_reason);
    out << "},\"event\":{\"kind\":"; value(out, snapshot.event.kind);
    out << ",\"id\":" << snapshot.event.id << ",\"detail\":";
    value(out, snapshot.event.detail);
    out << "}}";
    return out.str();
}

void write_snapshot(std::ostream& output, const Snapshot& snapshot) {
    output << snapshot_json(snapshot) << '\n';
    if (!output) throw std::ios_base::failure("cannot write protocol snapshot");
}

void write_model_config(std::ostream& output, const Config& c) {
    if (c.rolling) throw std::invalid_argument("TLC model configuration requires a finite reference scenario");
    std::ostringstream text;
    text.imbue(std::locale::classic());
    text << "SPECIFICATION Spec\nCONSTANTS\n"
           << "    NumInputs = " << c.num_inputs << '\n'
           << "    NumSlots = " << c.num_slots << '\n'
           << "    InputCapacity = " << c.input_capacity << '\n'
           << "    AudioCapacity = " << c.audio_capacity << '\n'
           << "    MaxJobs = " << c.max_jobs << '\n'
           << "    InterruptBudget = " << c.interrupt_budget << '\n'
           << "    SuspendBudget = " << c.suspend_budget << '\n'
           << "    AllowFaults = " << (c.allow_faults ? "TRUE" : "FALSE") << '\n'
           << "INVARIANT Safety\n";
    output << text.str();
    if (!output) throw std::ios_base::failure("cannot write protocol model configuration");
}

}  // namespace omni

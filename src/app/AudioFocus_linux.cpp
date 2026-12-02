// Headphones, Bluetooth and calls on Linux (see AudioFocus.h): the PulseAudio watcher (PipeWire's pulse server too).
//
// A device is a sink, its id the sink's name (what the audio engine's output calls it). personal: the sink's active port
// is headphones / a headset / a handset / hands-free (pulse's port type, else its name), or the device's form factor
// says so, or it sits on Bluetooth. Pulling headphones out of a jack usually keeps the sink and switches its port to the
// speakers: that is reported as the personal device going away (StateChanged, inactive) and plugging them back in as
// its return, so the rules treat it like Windows' separate headphone endpoint.
//
// Calls: a playback or recording stream with the "phone" role (media.role, what VoIP apps set; PulseAudio's own
// module-role-cork reacts to the same) starts a call, the last one ending ends it. optOut has nothing to opt out of
// here (ShadeTube's stream carries no role that a role-ducking module would match).
//
// Everything runs on the pulse threaded main loop's thread, which is the "watcher thread" events are reported on. When
// no pulse server answers (plain ALSA), the watcher reports Init with the default device unknown and stays quiet.
#include "app/AudioFocus.h"

#include "core/Log.h"
#include "core/Utf.h"

#include <pulse/pulseaudio.h>

#include <atomic>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>

namespace st::app::audiofocus {

namespace {

bool personalPort(const pa_sink_port_info* port) {
    if (!port) return false;
#if PA_CHECK_VERSION(14, 0, 0)
    switch (port->type) {
    case PA_DEVICE_PORT_TYPE_HEADPHONES:
    case PA_DEVICE_PORT_TYPE_HEADSET:
    case PA_DEVICE_PORT_TYPE_HANDSET:
    case PA_DEVICE_PORT_TYPE_EARPIECE:
    case PA_DEVICE_PORT_TYPE_HANDSFREE: return true;
    case PA_DEVICE_PORT_TYPE_SPEAKER:
    case PA_DEVICE_PORT_TYPE_HDMI:
    case PA_DEVICE_PORT_TYPE_SPDIF:
    case PA_DEVICE_PORT_TYPE_LINE: return false;
    default: break;
    }
#endif
    const std::string name = port->name ? port->name : "";
    return name.find("headphone") != std::string::npos || name.find("headset") != std::string::npos ||
           name.find("handsfree") != std::string::npos || name.find("headset-output") != std::string::npos;
}

bool personalSink(const pa_sink_info* i) {
    if (personalPort(i->active_port)) return true;
    const char* bus = pa_proplist_gets(i->proplist, PA_PROP_DEVICE_BUS);
    if (bus && std::strcmp(bus, "bluetooth") == 0) return true;
    const char* form = pa_proplist_gets(i->proplist, PA_PROP_DEVICE_FORM_FACTOR);
    if (form)
        for (const char* f : {"headphone", "headset", "handset", "hands-free"})
            if (std::strcmp(form, f) == 0) return true;
    return false;
}

bool phoneRole(const pa_proplist* p) {
    const char* role = p ? pa_proplist_gets(p, PA_PROP_MEDIA_ROLE) : nullptr;
    return role && std::strcmp(role, "phone") == 0;
}

} // namespace

struct Watcher::Impl {
    std::function<void(const Event&)> sink;
    pa_threaded_mainloop* loop = nullptr;
    pa_context* context = nullptr;
    std::atomic<bool> running{false};

    // Main loop thread only (or under its lock).
    std::wstring preferred;
    std::string defaultSink;
    bool initDone = false;
    std::map<uint32_t, std::string> sinkNames;   // index -> name (a removal only carries the index)
    std::map<std::string, bool> sinkPersonal;    // name -> personal, as last seen
    std::set<uint32_t> phoneStreams;             // sink inputs / source outputs with the phone role (ids tagged)
    bool inCall = false;

    void report(const Event& e) {
        if (sink) sink(e);
    }

    bool preferredPresent() const {
        if (preferred.empty()) return false;
        const std::string want = toUtf8(preferred);
        for (const auto& [index, name] : sinkNames)
            if (name == want) return true;
        return false;
    }

    Device device(const std::string& name) const {
        const auto it = sinkPersonal.find(name);
        return {toWide(name), it != sinkPersonal.end() && it->second};
    }

    // ---- queries (their callbacks run on the main loop thread) ----

    void querySinks() {
        if (pa_operation* o = pa_context_get_sink_info_list(context, &Impl::onSink, this)) pa_operation_unref(o);
    }
    void queryServer() {
        if (pa_operation* o = pa_context_get_server_info(context, &Impl::onServer, this)) pa_operation_unref(o);
    }
    void queryStreams() {
        if (pa_operation* o = pa_context_get_sink_input_info_list(context, &Impl::onSinkInput, this)) pa_operation_unref(o);
        if (pa_operation* o = pa_context_get_source_output_info_list(context, &Impl::onSourceOutput, this)) pa_operation_unref(o);
    }

    static void onSink(pa_context*, const pa_sink_info* i, int eol, void* user) {
        auto* self = static_cast<Impl*>(user);
        if (eol) {
            if (!self->initDone) self->queryServer();   // the sinks first, then the default: Init knows both
            return;
        }
        if (!i || !i->name) return;
        const std::string name = i->name;
        const bool personal = personalSink(i);
        const bool known = self->sinkPersonal.count(name) > 0;
        const bool was = known && self->sinkPersonal[name];
        self->sinkNames[i->index] = name;
        self->sinkPersonal[name] = personal;
        if (!self->initDone) return;
        if (!known) {
            self->report({Event::Kind::StateChanged, self->device(name), true});   // a device came
        } else if (was != personal) {
            // The same sink switched ports: headphones pulled out of (or back into) the jack.
            self->report({Event::Kind::StateChanged, {toWide(name), true}, personal});
        }
    }

    static void onServer(pa_context*, const pa_server_info* i, void* user) {
        auto* self = static_cast<Impl*>(user);
        const std::string def = i && i->default_sink_name ? i->default_sink_name : "";
        if (!self->initDone) {
            self->initDone = true;
            self->defaultSink = def;
            self->report({Event::Kind::Init, self->device(def), self->preferredPresent()});
            self->queryStreams();
            return;
        }
        if (def == self->defaultSink) return;
        self->defaultSink = def;
        self->report({Event::Kind::DefaultChanged, self->device(def), true});
    }

    void phoneStream(uint32_t key, bool phone) {
        if (phone) phoneStreams.insert(key);
        else phoneStreams.erase(key);
        updateCall();
    }

    void updateCall() {
        const bool call = !phoneStreams.empty();
        if (call == inCall) return;
        inCall = call;
        report({call ? Event::Kind::CallStarted : Event::Kind::CallEnded, {}, false});
    }

    static void onSinkInput(pa_context*, const pa_sink_input_info* i, int eol, void* user) {
        if (eol || !i) return;
        static_cast<Impl*>(user)->phoneStream(i->index, phoneRole(i->proplist));
    }
    static void onSourceOutput(pa_context*, const pa_source_output_info* i, int eol, void* user) {
        if (eol || !i) return;
        static_cast<Impl*>(user)->phoneStream(i->index | 0x80000000u, phoneRole(i->proplist));
    }

    static void onEvent(pa_context* c, pa_subscription_event_type_t t, uint32_t index, void* user) {
        auto* self = static_cast<Impl*>(user);
        const auto facility = t & PA_SUBSCRIPTION_EVENT_FACILITY_MASK;
        const auto type = t & PA_SUBSCRIPTION_EVENT_TYPE_MASK;
        switch (facility) {
        case PA_SUBSCRIPTION_EVENT_SINK:
            if (type == PA_SUBSCRIPTION_EVENT_REMOVE) {
                const auto it = self->sinkNames.find(index);
                if (it == self->sinkNames.end()) return;
                const std::string name = it->second;
                self->sinkNames.erase(it);
                if (self->initDone) self->report({Event::Kind::StateChanged, self->device(name), false});
                self->sinkPersonal.erase(name);
            } else if (pa_operation* o = pa_context_get_sink_info_by_index(c, index, &Impl::onSink, self)) {
                pa_operation_unref(o);
            }
            break;
        case PA_SUBSCRIPTION_EVENT_SERVER: self->queryServer(); break;
        case PA_SUBSCRIPTION_EVENT_SINK_INPUT:
            if (type == PA_SUBSCRIPTION_EVENT_REMOVE) self->phoneStream(index, false);
            else if (pa_operation* o = pa_context_get_sink_input_info(c, index, &Impl::onSinkInput, self)) pa_operation_unref(o);
            break;
        case PA_SUBSCRIPTION_EVENT_SOURCE_OUTPUT:
            if (type == PA_SUBSCRIPTION_EVENT_REMOVE) self->phoneStream(index | 0x80000000u, false);
            else if (pa_operation* o = pa_context_get_source_output_info(c, index, &Impl::onSourceOutput, self)) pa_operation_unref(o);
            break;
        default: break;
        }
    }

    static void onState(pa_context* c, void* user) {
        auto* self = static_cast<Impl*>(user);
        switch (pa_context_get_state(c)) {
        case PA_CONTEXT_READY: {
            self->running = true;
            pa_context_set_subscribe_callback(c, &Impl::onEvent, self);
            const auto mask = static_cast<pa_subscription_mask_t>(PA_SUBSCRIPTION_MASK_SINK | PA_SUBSCRIPTION_MASK_SERVER |
                                                                  PA_SUBSCRIPTION_MASK_SINK_INPUT | PA_SUBSCRIPTION_MASK_SOURCE_OUTPUT);
            if (pa_operation* o = pa_context_subscribe(c, mask, nullptr, nullptr)) pa_operation_unref(o);
            self->querySinks();
            break;
        }
        case PA_CONTEXT_FAILED:
        case PA_CONTEXT_TERMINATED:
            if (self->running) ST_LOG_INFO("audiofocus", "the PulseAudio connection ended");
            self->running = false;
            if (!self->initDone) {   // no server: report what little is known, once
                self->initDone = true;
                self->report({Event::Kind::Init, {}, false});
            }
            pa_threaded_mainloop_signal(self->loop, 0);
            break;
        default: break;
        }
    }
};

Watcher::Watcher(std::function<void(const Event&)> sink, std::wstring preferred, bool) : impl_(std::make_unique<Impl>()) {
    Impl& d = *impl_;
    d.sink = std::move(sink);
    d.preferred = std::move(preferred);
    d.loop = pa_threaded_mainloop_new();
    if (!d.loop) return;
    pa_proplist* props = pa_proplist_new();
    pa_proplist_sets(props, PA_PROP_APPLICATION_NAME, "ShadeTube");
    pa_proplist_sets(props, PA_PROP_APPLICATION_ID, "shadetube");
    d.context = pa_context_new_with_proplist(pa_threaded_mainloop_get_api(d.loop), "ShadeTube", props);
    pa_proplist_free(props);
    if (!d.context) return;
    pa_context_set_state_callback(d.context, &Impl::onState, &d);
    pa_threaded_mainloop_lock(d.loop);
    const bool started = pa_threaded_mainloop_start(d.loop) >= 0;
    if (started && pa_context_connect(d.context, nullptr, PA_CONTEXT_NOAUTOSPAWN, nullptr) < 0) {
        ST_LOG_INFO("audiofocus", "no PulseAudio server: headphone / call events are off");
        d.initDone = true;
        d.report({Event::Kind::Init, {}, false});
    }
    pa_threaded_mainloop_unlock(d.loop);
}

Watcher::~Watcher() {
    Impl& d = *impl_;
    if (d.loop) {
        pa_threaded_mainloop_lock(d.loop);
        if (d.context) {
            pa_context_set_state_callback(d.context, nullptr, nullptr);
            pa_context_set_subscribe_callback(d.context, nullptr, nullptr);
            pa_context_disconnect(d.context);
        }
        pa_threaded_mainloop_unlock(d.loop);
        pa_threaded_mainloop_stop(d.loop);
        if (d.context) pa_context_unref(d.context);
        pa_threaded_mainloop_free(d.loop);
    }
}

void Watcher::setPreferred(std::wstring id) {
    Impl& d = *impl_;
    if (!d.loop) return;
    pa_threaded_mainloop_lock(d.loop);
    const bool changed = d.preferred != id;
    d.preferred = std::move(id);
    // As on Windows: the rules learn whether the newly picked device is present.
    if (changed && d.initDone && d.running) d.report({Event::Kind::Init, d.device(d.defaultSink), d.preferredPresent()});
    pa_threaded_mainloop_unlock(d.loop);
}

void Watcher::setOptOut(bool) {}

bool Watcher::running() const { return impl_->running; }

} // namespace st::app::audiofocus

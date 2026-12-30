
#include "localgpu.h"
#include "../options.h"
#include "../multilangmgr.h"
#include <glibmm/fileutils.h>
#include <glibmm/miscutils.h>
#include <ctime>
#include <fstream>
#include <sstream>

namespace {
Glib::ustring jsonEscape(const Glib::ustring& s) {
    Glib::ustring o;
    for (auto c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += c; }
        else if (c == '\n') o += "\\n";
        else o += c;
    }
    return o;
}
bool readFile(const Glib::ustring& path, std::string& out) {
    try { out = Glib::file_get_contents(path); return true; }
    catch (...) { return false; }
}
bool contains(const std::string& s, const char* needle) { return s.find(needle) != std::string::npos; }
}

LocalGpu::LocalGpu()
    : Gtk::Expander(M("TP_LOCALGPU_LABEL")), sendBtn(M("TP_LOCALGPU_SEND")),
      openBtn(M("TP_LOCALGPU_OPEN")), retryBtn(M("TP_LOCALGPU_RETRY"))
{
    auto& opt = App::get().options();
    if (opt.localGpuInbox.empty() || opt.localGpuInbox.find("Documents_QNAS") == Glib::ustring::npos)
        opt.localGpuInbox = Glib::build_filename(Glib::get_home_dir(), "Documents_QNAS", "AI", "rawtherapee-fork", "muse-space", "desktop-gpu", "inbox");
    if (opt.localGpuOutbox.empty() || opt.localGpuOutbox.find("Documents_QNAS") == Glib::ustring::npos)
        opt.localGpuOutbox = Glib::build_filename(Glib::get_home_dir(), "Documents_QNAS", "AI", "rawtherapee-fork", "muse-space", "desktop-gpu", "outbox");
    auto* box = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4));
    for (auto s : {"juggernaut-florence-inpaint","flux-kontext-q6","sd15-florence-inpaint"})
        scenario.append(s);
    scenario.set_active(0);
    prompt.set_placeholder_text(M("TP_LOCALGPU_PROMPT"));
    seed.set_range(0, 999999); seed.set_value(42); seed.set_increments(1, 10);
    steps.set_range(1, 60); steps.set_value(20); steps.set_increments(1, 5);
    strength.set_range(0.0, 1.0); strength.set_value(0.85); strength.set_digits(2);
    negative.set_text("3d render, cartoon, anime, painting, airbrushed, plastic skin, heavy makeup, deformed, bad anatomy, extra fingers, cross-eyed, blurry, watermark, text");
    for (auto s : {"off","depth","canny","openpose"}) controlnet.append(s);
    controlnet.set_active(3); // openpose default
    for (auto s : {"5060","5080"}) gpu.append(s);
    gpu.set_active(0);
    cropCheck.set_label("Crop mask + stitch"); cropCheck.set_active(true);
    fullMaskCheck.set_label("Full mask (bypass Florence)");
    detailPasses.set_range(0, 2); detailPasses.set_value(2); detailPasses.set_increments(1, 1);
    hires.set_range(1.0, 2.0); hires.set_value(1.5); hires.set_digits(2);
    inboxEntry.set_text(opt.localGpuInbox);
    outboxEntry.set_text(opt.localGpuOutbox);
    auto row = [&](const char* label, Gtk::Widget& w) {
        auto* h = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
        h->pack_start(*Gtk::manage(new Gtk::Label(label)), Gtk::PACK_SHRINK);
        h->pack_start(w, Gtk::PACK_EXPAND_WIDGET);
        box->pack_start(*h, Gtk::PACK_SHRINK);
    };
    row("Workflow", scenario); row("Prompt", prompt); row("Negative", negative);
    maskPrompt.set_placeholder_text("Mask: describe object (Florence2)");
    maskFile.set_placeholder_text("Mask file PNG (drawn mask)");
    row("Mask text", maskPrompt); row("Mask file", maskFile);
    photo2File.set_placeholder_text("Image 2: drag image here or type path");
    {
        std::vector<Gtk::TargetEntry> targets;
        targets.push_back(Gtk::TargetEntry("text/uri-list"));
        photo2File.drag_dest_set(targets, Gtk::DEST_DEFAULT_ALL, Gdk::ACTION_COPY);
        photo2File.signal_drag_data_received().connect(
            [this](const Glib::RefPtr<Gdk::DragContext>& context, int, int,
                   const Gtk::SelectionData& data, guint, guint time) {
                bool ok = false;
                auto uris = data.get_uris();
                if (!uris.empty()) {
                    try {
                        photo2File.set_text(Glib::filename_from_uri(uris[0]));
                        setStatus("Image 2: " + photo2File.get_text());
                        ok = true;
                    } catch (...) { setStatus("Image 2: could not read dropped file path."); }
                }
                context->drag_finish(ok, false, time);
            });
    }
    row("Image 2", photo2File);
    row("Crop", cropCheck); row("Full mask", fullMaskCheck);
    row("ControlNet", controlnet); row("Detail passes", detailPasses);
    row("Seed", seed); row("Steps", steps); row("Strength", strength);
    row("Hires", hires); row("GPU", gpu);
    row("Inbox", inboxEntry); row("Outbox", outboxEntry);
    auto* btns = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    btns->pack_start(sendBtn, Gtk::PACK_EXPAND_WIDGET);
    btns->pack_start(retryBtn, Gtk::PACK_SHRINK);
    btns->pack_start(openBtn, Gtk::PACK_SHRINK);
    box->pack_start(*btns, Gtk::PACK_SHRINK);
    status.set_line_wrap(true); status.set_xalign(0);
    box->pack_start(status, Gtk::PACK_SHRINK);
    add(*box);
    openBtn.set_sensitive(false); retryBtn.set_sensitive(false);
    scenario.signal_changed().connect([this]() {
        auto sc = scenario.get_active_text();
        bool florence = sc != "flux-kontext-q6";
        cropCheck.set_active(sc == "juggernaut-florence-inpaint");
        cropCheck.set_sensitive(florence); fullMaskCheck.set_sensitive(florence);
        controlnet.set_sensitive(florence); maskPrompt.set_sensitive(florence);
        if (!florence) { fullMaskCheck.set_active(false); }
        else if (controlnet.get_active_text() == "off") { controlnet.set_active(3); }
    });
    cropCheck.set_sensitive(true); fullMaskCheck.set_sensitive(true);
    controlnet.set_sensitive(true); maskPrompt.set_sensitive(true);
    sendBtn.signal_clicked().connect(sigc::mem_fun(*this, &LocalGpu::onSend));
    retryBtn.signal_clicked().connect(sigc::mem_fun(*this, &LocalGpu::onRetry));
    openBtn.signal_clicked().connect([this]() {
        if (!resultPath.empty())
            Gio::AppInfo::launch_default_for_uri(Glib::filename_to_uri(resultPath));
    });
    Glib::ustring why;
    setStatus(watcherOnline(why) ? Glib::ustring(M("TP_LOCALGPU_READY")) : why);
    show_all_children();
}
LocalGpu::~LocalGpu() { pollConn.disconnect(); }
void LocalGpu::setStatus(const Glib::ustring& s) { status.set_text(s); }
bool LocalGpu::watcherOnline(Glib::ustring& why) {
    std::string hb;
    auto path = Glib::build_filename(outboxEntry.get_text(), "heartbeat.json");
    if (!readFile(path, hb)) { why = M("TP_LOCALGPU_OFFLINE"); return false; }
    if (contains(hb, "\"comfy_ok\": false") || contains(hb, "\"comfy_ok\":false")) {
        why = M("TP_LOCALGPU_COMFY_DOWN"); return false;
    }
    return true;
}
void LocalGpu::onRetry() { seed.set_value(seed.get_value() + 1); onSend(); }
void LocalGpu::onSend() {
    auto& opt = App::get().options();
    opt.localGpuInbox = inboxEntry.get_text();
    opt.localGpuOutbox = outboxEntry.get_text();
    Glib::ustring why;
    if (!watcherOnline(why)) { setStatus(why); return; }
    if (!renderDerivative) { setStatus(M("TP_LOCALGPU_NOIMAGE")); return; }
    if (prompt.get_text().empty() && scenario.get_active_text() != "lama-removal") {
        setStatus(M("TP_LOCALGPU_NOPROMPT")); return;
    }
    std::time_t t = std::time(nullptr);
    char buf[64]; std::strftime(buf, sizeof(buf), "job-%Y%m%d-%H%M%S", std::localtime(&t));
    jobId = buf;
    Glib::ustring input = jobId + ".jpg";
    Glib::ustring output = jobId + "_result.png";
    Glib::ustring inPath = Glib::build_filename(opt.localGpuInbox, input);
    setStatus(M("TP_LOCALGPU_RENDERING"));
    if (!renderDerivative(inPath)) { setStatus(M("TP_LOCALGPU_RENDERFAIL")); return; }
    std::ostringstream js;
    auto sc = scenario.get_active_text();
    bool florence = sc != "flux-kontext-q6";
    js << "{\"id\":\"" << jobId << "\",\"scenario\":\"" << sc
       << "\",\"input\":\"" << input << "\",\"prompt\":\"" << jsonEscape(prompt.get_text())
       << "\",\"seed\":" << int(seed.get_value()) << ",\"steps\":" << int(steps.get_value())
       << ",\"strength\":" << strength.get_value()
       << ",\"hires\":" << hires.get_value()
       << ",\"detail_passes\":" << int(detailPasses.get_value())
       << ",\"gpu\":\"" << gpu.get_active_text() << "\"";
    if (!photo2File.get_text().empty())
        js << ",\"input2\":\"" << jsonEscape(photo2File.get_text()) << "\"";
    if (!negative.get_text().empty())
        js << ",\"negative_prompt\":\"" << jsonEscape(negative.get_text()) << "\"";
    if (florence) {
        js << ",\"crop\":" << (cropCheck.get_active() ? "true" : "false");
        if (fullMaskCheck.get_active()) js << ",\"full_mask\":true";
        if (!maskPrompt.get_text().empty())
            js << ",\"mask_prompt\":\"" << jsonEscape(maskPrompt.get_text()) << "\"";
        if (!maskFile.get_text().empty())
            js << ",\"mask\":\"" << jsonEscape(maskFile.get_text()) << "\"";
        if (controlnet.get_active_text() != "off")
            js << ",\"controlnet\":\"" << controlnet.get_active_text() << "\"";
    }
    js << ",\"output\":\"" << output << "\"}";
    Glib::ustring tmp = Glib::build_filename(opt.localGpuInbox, jobId + ".json.tmp");
    Glib::ustring dst = Glib::build_filename(opt.localGpuInbox, jobId + ".json");
    try {
        Glib::file_set_contents(tmp, js.str());
        Gio::File::create_for_path(tmp)->move(Gio::File::create_for_path(dst));
    } catch (...) { setStatus(M("TP_LOCALGPU_WRITEFAIL")); return; }
    resultPath = Glib::build_filename(opt.localGpuOutbox, output);
    startTime = (long long)t;
    sendBtn.set_sensitive(false); openBtn.set_sensitive(false); retryBtn.set_sensitive(false);
    setStatus(Glib::ustring::compose(M("TP_LOCALGPU_QUEUED"), jobId));
    pollConn.disconnect();
    pollConn = Glib::signal_timeout().connect_seconds(sigc::mem_fun(*this, &LocalGpu::poll), 2);
}
bool LocalGpu::poll() {
    auto& opt = App::get().options();
    std::string st;
    auto path = Glib::build_filename(opt.localGpuOutbox, jobId + ".status.json");
    long long elapsed = (long long)std::time(nullptr) - startTime;
    if (readFile(path, st)) {
        sendBtn.set_sensitive(true);
        if (contains(st, "\"ok\": true") || contains(st, "\"ok\":true")) {
            setStatus(Glib::ustring::compose(M("TP_LOCALGPU_DONE"), (int)elapsed));
            openBtn.set_sensitive(true); retryBtn.set_sensitive(true);
        } else {
            setStatus(Glib::ustring::compose(M("TP_LOCALGPU_FAILED"), Glib::ustring(st.substr(0, 300))));
            retryBtn.set_sensitive(true);
        }
        return false;
    }
    std::string hb;
    bool running = readFile(Glib::build_filename(opt.localGpuOutbox, "heartbeat.json"), hb)
                   && contains(hb, jobId.c_str());
    setStatus(Glib::ustring::compose(running ? M("TP_LOCALGPU_RUNNING") : M("TP_LOCALGPU_WAITING"), (int)elapsed));
    return true;
}

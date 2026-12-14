#include "panel.hpp"

#include <alsa/asoundlib.h>

#include <iomanip>
#include <memory>
#include <sstream>

namespace sutge::web {
namespace {

std::string escape(std::string_view value) {
    std::string out;
    for (char ch : value) {
        switch (ch) {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        default: out += ch;
        }
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> devices() {
    std::vector<std::pair<std::string, std::string>> result;
    int card = -1;
    while (snd_card_next(&card) >= 0 && card >= 0) {
        snd_ctl_t* handle = nullptr;
        const auto address = "hw:" + std::to_string(card);
        if (snd_ctl_open(&handle, address.c_str(), SND_CTL_NONBLOCK) < 0) continue;
        std::unique_ptr<snd_ctl_t, decltype(&snd_ctl_close)> control(handle, snd_ctl_close);
        snd_ctl_card_info_t* info;
        snd_ctl_card_info_alloca(&info);
        if (snd_ctl_card_info(handle, info) < 0) continue;
        snd_pcm_info_t* pcm;
        snd_pcm_info_alloca(&pcm);
        int device = -1;
        while (snd_ctl_pcm_next_device(handle, &device) >= 0 && device >= 0) {
            snd_pcm_info_set_device(pcm, device);
            snd_pcm_info_set_subdevice(pcm, 0);
            snd_pcm_info_set_stream(pcm, SND_PCM_STREAM_PLAYBACK);
            if (snd_ctl_pcm_info(handle, pcm) < 0) continue;
            result.emplace_back("hw:CARD=" + std::string(snd_ctl_card_info_get_id(info)) +
                                ",DEV=" + std::to_string(device),
                                std::string(snd_ctl_card_info_get_name(info)) + " · " + snd_pcm_info_get_name(pcm));
        }
    }
    return result;
}

void option(std::ostringstream& html, std::string_view value, std::string_view name, bool selected) {
    html << "<option value=\"" << escape(value) << "\"" << (selected ? " selected" : "") << '>'
         << escape(name) << "</option>";
}

void device_picker(std::ostringstream& html, const std::string& selected) {
    const auto choices = devices();
    if (choices.empty()) {
        html << R"(<label>Dispositivo ALSA<input name="device" required maxlength="128"
placeholder="hw:CARD=Lite,DEV=0" value=")" << escape(selected) << "\"></label>";
        return;
    }
    html << R"(<label>Dispositivo ALSA<select name="device">)";
    option(html, "", "Seleccionar u otro dispositivo", selected.empty());
    bool found = false;
    for (const auto& [id, label] : choices) {
        option(html, id, label, id == selected);
        found |= id == selected;
    }
    if (!found && !selected.empty()) option(html, selected, selected + " · no detectado", true);
    html << R"(</select></label><details><summary>Otro dispositivo ALSA</summary>
<label>Selector manual<input name="custom_device" maxlength="128" placeholder="hw:CARD=Lite,DEV=0"></label>
<p>Selecciona «Seleccionar u otro dispositivo» para usar este valor.</p></details>)";
}

void numeric(std::ostringstream& html, std::string_view name, std::string_view label,
             unsigned value, unsigned minimum, unsigned maximum, std::string_view unit) {
    html << "<label>" << label << "<span class=\"number\"><input required type=\"number\" name=\""
         << name << "\" value=\"" << value << "\" min=\"" << minimum << "\" max=\"" << maximum
         << "\"><span>" << unit << "</span></span></label>";
}

void form(std::ostringstream& html, std::string_view route, std::string_view csrf) {
    html << "<form method=\"post\" action=\"" << route << "\">"
         << "<input type=\"hidden\" name=\"csrf\" value=\"" << escape(csrf) << "\">";
}

void mixer_target(std::ostringstream& html, const Settings& settings) {
    html << "<input type=\"hidden\" name=\"device\" value=\"" << escape(settings.audio.device)
         << "\"><input type=\"hidden\" name=\"target\" value=\"" << escape(mixer_value(settings.mixer)) << "\">";
}

void mixer_panel(std::ostringstream& html, const Settings& settings, std::string_view csrf) {
    html << "<section><header><h2>Mixer ALSA</h2><p>Los cambios de nivel se aplican al instante.</p></header>";
    if (settings.audio.device.empty()) {
        html << "<p class=\"message\">Guarda primero el dispositivo de salida.</p></section>";
        return;
    }
    try {
        const HardwareMixer mixer(settings.audio.device, settings.mixer);
        const auto controls = mixer.elements();
        if (controls.empty()) {
            html << "<p class=\"message\">ALSA no anuncia un control de volumen para este dispositivo.</p></section>";
            return;
        }
        form(html, "/mixer-select", csrf);
        mixer_target(html, settings);
        html << R"(<label>Control<select name="element">)";
        option(html, "", "Automático", !settings.mixer);
        bool matched = false;
        for (const auto& control : controls) {
            const auto& id = control.id;
            const auto value = std::to_string(id.index) + ':' + id.name;
            const auto selected = settings.mixer == id;
            matched |= selected;
            option(html, value, id.name + " · " + std::to_string(id.index), selected);
        }
        if (settings.mixer && !matched) {
            const auto& id = *settings.mixer;
            option(html, std::to_string(id.index) + ':' + id.name, id.name + " · no disponible", true);
        }
        html << R"(</select></label><button class="secondary">Guardar control</button></form>)";
        if (!settings.mixer && controls.size() != 1) {
            html << "<p class=\"message\">Selecciona cuál de los controles gestiona el volumen.</p></section>";
            return;
        }
        const auto state = mixer.state();
        form(html, "/volume", csrf);
        mixer_target(html, settings);
        numeric(html, "volume", "Nivel", state.percent, 0, 100, "%");
        if (state.centidb) {
            html << "<p class=\"muted\">" << std::fixed << std::setprecision(2)
                 << *state.centidb / 100.0 << " dB</p>";
        }
        html << R"(<button class="secondary">Aplicar nivel</button></form>)";
        if (state.muted) {
            form(html, "/mute", csrf);
            mixer_target(html, settings);
            html << R"(<button class="secondary" name="mute" value=")" << (*state.muted ? "0" : "1")
                 << "\">" << (*state.muted ? "Activar sonido" : "Silenciar") << "</button></form>";
        }
    } catch (const std::exception& e) {
        html << "<p class=\"message\">" << escape(e.what()) << "</p>";
    }
    html << "</section>";
}

constexpr std::string_view page = R"SUTGE(<!doctype html>
<html lang="es" data-skin="sutge"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Sutge-Render · Ajustes</title>
<style>
:root{color-scheme:dark;--base:#080809;--panel:#151517;--control:#1c1c1e;--line:#303034;--edge:#454549;--text:#ededf0;--sub:#b6b4b1;--amber:#ffb255}
*{box-sizing:border-box}
body{min-height:100vh;margin:0;color:var(--text);font:15px/1.5 Arial,sans-serif;background:repeating-linear-gradient(0deg,#ffffff04 0 1px,transparent 1px 3px),radial-gradient(ellipse at 50% 12%,#202023,var(--base) 58%);background-attachment:fixed}
main{width:min(1080px,100%);margin:auto;padding:24px 24px 56px}
.masthead{display:flex;align-items:center;justify-content:space-between;flex-wrap:wrap;gap:10px 24px;padding-bottom:15px;border-bottom:1px solid var(--edge)}
.brand{display:inline-flex;align-items:baseline;color:#fff;font-size:clamp(23px,5vw,32px);font-weight:800;line-height:1;letter-spacing:-.045em;white-space:nowrap}
.brand-suffix{margin-left:9px;color:var(--amber);font-size:.53em;letter-spacing:.14em}
.version{font:12px/1.45 ui-monospace,monospace;color:var(--sub);white-space:nowrap}
h1{font-size:clamp(27px,5vw,38px);line-height:1.12;letter-spacing:-.035em;margin:24px 0 7px}
h2{font-size:13px;font-weight:650;letter-spacing:.09em;text-transform:uppercase;margin:0 0 6px}
p{margin:0 0 12px;color:var(--sub)}
.layout{display:grid;grid-template-columns:minmax(0,1.35fr) minmax(0,1fr);gap:14px;margin-top:18px;align-items:start}
section{min-width:0;background:linear-gradient(180deg,#1b1b1e,var(--panel) 64px);padding:20px;border:1px solid var(--edge);border-radius:6px;box-shadow:inset 0 1px #ffffff08}
fieldset{border:0;border-top:1px solid var(--line);margin:17px 0 0;padding:12px 0 0;min-width:0}
legend{font-size:12px;font-weight:700;letter-spacing:.08em;text-transform:uppercase;padding:0 8px 0 0;color:var(--sub)}
.grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));gap:0 12px}
label{display:block;font-weight:600;margin:11px 0 14px;color:var(--sub)}
input,select,button{font:inherit}
input,select{width:100%;margin-top:5px;min-height:44px;background:var(--control);border:1px solid var(--edge);border-radius:4px;color:var(--text);padding:8px 10px}
input[name=device],input[name=custom_device],input[type=number]{font-family:ui-monospace,monospace;font-variant-numeric:tabular-nums}
.number{display:flex;align-items:baseline;gap:8px}.number>span{color:var(--sub);font-weight:400}.number input{min-width:0}
button{border:1px solid var(--amber);border-radius:4px;background:var(--control);color:var(--amber);padding:10px 15px;min-height:44px;font-weight:700;cursor:pointer}
button.secondary{color:var(--text);border-color:var(--edge)}
button:hover,button.secondary:hover{background:#303034;border-color:var(--amber);color:var(--amber)}
button:focus-visible,input:focus-visible,select:focus-visible,summary:focus-visible{outline:2px solid var(--amber);outline-offset:3px}
.message{background:#26221e;color:#f5d6ad;border:1px solid #61492d;padding:10px 12px;border-radius:4px;overflow-wrap:anywhere;margin-top:12px}
.error{background:#2c1a1b;border-color:#824943;color:#ffe1de}.muted{margin-top:-7px}
section form+form{margin-top:16px}
.runtime{margin-top:18px}.runtime dl{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:10px;margin-bottom:0}
.runtime dl>div{border:1px solid var(--line);border-radius:4px;background:#141416;padding:8px 10px}
.runtime dt{color:var(--sub);font-size:.8125rem}.runtime dd{margin:0;overflow-wrap:anywhere;font-family:ui-monospace,monospace}
@media(max-width:720px){main{padding:20px 14px 40px}.layout{grid-template-columns:1fr;gap:12px}section{padding:16px}input,select{font-size:16px}}
@media(max-width:520px){.runtime dl{grid-template-columns:repeat(2,minmax(0,1fr))}}
</style></head><body><main>
<header class="masthead">
<div class="brand" aria-label="Sutge-Render">SUTGE<span class="brand-suffix" aria-hidden="true">RENDER</span></div>
<span class="version">v)SUTGE" SUTGE_RENDER_VERSION R"SUTGE(</span>
</header>
<h1>Ajustes del motor</h1>
)SUTGE";

} // namespace

std::string mixer_value(const std::optional<MixerElementId>& mixer) {
    return mixer ? std::to_string(mixer->index) + ':' + mixer->name : std::string{};
}

std::string render_status(const RendererStatus& status) {
    const auto& output = status.progress.output;
    std::ostringstream html;
    html << "<h2>Estado del renderer</h2><p>";
    switch (status.state) {
    case State::empty: html << "Esperando una pista por UPnP"; break;
    case State::buffering: html << "Preparando reproducción"; break;
    case State::playing: html << "Reproduciendo"; break;
    case State::paused: html << "En pausa"; break;
    case State::recovering: html << "Recuperando conexión"; break;
    case State::failed: html << "Error de reproducción"; break;
    case State::stopped: html << "Detenido"; break;
    }
    html << "</p>";
    if (!status.error.empty()) html << "<p class=\"message error\">" << escape(status.error) << "</p>";
    if (output.rate) {
        html << "<dl><div><dt>Dispositivo activo</dt><dd>" << escape(output.device)
             << "</dd></div><div><dt>Formato ALSA</dt><dd>" << escape(output.format) << " · "
             << output.rate << " Hz</dd></div><div><dt>Canales</dt><dd>" << output.channels
             << "</dd></div><div><dt>Búfer negociado</dt><dd>" << output.buffer_frames << " frames</dd></div>"
             << "<div><dt>Período negociado</dt><dd>" << output.period_frames << " frames</dd></div>"
             << "<div><dt>Underruns</dt><dd>" << status.progress.xruns << "</dd></div></dl>";
    }
    return html.str();
}

std::string render_panel(const Settings& settings, std::string_view csrf,
                         std::string_view message, bool error, const RendererStatus* status) {
    const auto& audio = settings.audio;
    std::ostringstream html;
    html << page;
    if (!message.empty()) {
        html << "<p role=\"status\" class=\"message" << (error ? " error" : "") << "\">"
             << escape(message) << "</p>";
    }
    if (status) html << "<section class=\"runtime\" id=\"runtime\">" << render_status(*status) << "</section>";
    html << R"(<div class="layout"><section><header><h2>Salida de audio</h2>
<p>Los ajustes de salida se aplican al iniciar la próxima sesión.</p></header>)";
    form(html, "/settings", csrf);
    if (status) {
        html << "<label>Nombre UPnP<input name=\"name\" required maxlength=\"64\" value=\""
             << escape(settings.name) << "\"></label><p>El nombre se aplica al reiniciar el renderer.</p>";
    }
    device_picker(html, audio.device);
    html << R"(<label>Salida DSD<select name="dsd">)";
    option(html, "off", "Desactivada", audio.dsd == DsdOutput::disabled);
    option(html, "native", "DSD nativo", audio.dsd == DsdOutput::native);
    option(html, "dop", "DoP", audio.dsd == DsdOutput::dop);
    html << R"(</select></label><fieldset><legend>Búfer ALSA</legend><div class="grid">)";
    numeric(html, "buffer_ms", "Búfer solicitado", audio.buffer_ms, 20, 2000, "ms");
    numeric(html, "period_ms", "Período solicitado", audio.period_ms, 5, 200, "ms");
    html << R"(</div></fieldset><fieldset><legend>Red HTTP</legend><div class="grid">)";
    numeric(html, "http_stall_seconds", "Espera sin datos", audio.http_stall_seconds, 1, 60, "s");
    numeric(html, "http_retries", "Reintentos", audio.http_retries, 0, 10, "");
    html << "</div></fieldset><button>Guardar ajustes</button></form></section>";
    mixer_panel(html, settings, csrf);
    html << "</div></main>";
    if (status) html << R"(<script src="/status.js" defer></script>)";
    html << "</body></html>";
    return html.str();
}

} // namespace sutge::web

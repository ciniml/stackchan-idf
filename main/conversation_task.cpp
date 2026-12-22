// SPDX-FileCopyrightText: 2026 Kenta IDA <fuga@fugafuga.org>
// SPDX-License-Identifier: BSL-1.0

#include "conversation_task.hpp"
#include "agent_delegate.hpp"
#include "agent_tools.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <vector>

#include <M5Unified.h>
#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "avatar/expression.hpp"
#include "board/si12t_touch.hpp"
#include "conversation/gemini_live_client.hpp"
#include "conversation/metrics.hpp"
#include "conversation/openai_realtime_client.hpp"
#include "conversation/xiaozhi_client.hpp"
#include "utf8.hpp"
#include "wifi_sta.hpp"

#include <jtts/jtts.hpp>

#include <lwip/sockets.h>

namespace stackchan::app {

namespace {

namespace conv = stackchan::conversation;

constexpr const char* kTag = "conv-task";

// Audio rates depend on the selected provider:
//   OpenAI Realtime: µ-law @ 8 kHz both directions (encoded inside the
//                    client, this task just deals in PCM16).
//   Gemini Live:     PCM16 @ 16 kHz uplink, PCM16 @ 24 kHz downlink.
// The values used here are PCM16 sample rates the client expects/produces;
// any companding happens inside the ConversationService impl.
constexpr std::size_t kMaxMicChunkSamples = 640; // worst case: 40 ms @ 16 kHz
constexpr std::uint32_t kEnvelopeStepMs = 16;

// Playback ring: M5.Speaker.playRaw references the buffer (no copy) and its
// resampler reads it sample-by-sample. If that buffer is in PSRAM it contends
// with the render task's 30 fps sprite traffic and the I2S DMA underruns
// (choppy playback). So the reply is accumulated in PSRAM but played back in
// segments copied into this small internal-RAM ring — the speaker only ever
// reads from fast SRAM. 3 buffers: M5.Speaker holds 2, we always have 1 free.
// The sizes live in conversation_task.hpp so app_main can pre-allocate the
// ring at boot — see ConversationTaskArgs::seg_buf.
constexpr std::size_t kSegmentSamples = kConversationSegmentSamples;
constexpr std::size_t kSegmentBuffers = kConversationSegmentBuffers;
constexpr int kSpeakerChannel = 0;

// Streaming playback: start speaking once this many ms of reply audio has
// been buffered, rather than waiting for the whole reply. Jitter margin
// against network hiccups. Scaled to actual speaker_sample_rate_ at use.
constexpr std::uint32_t kJitterBufferMs = 300;

// Mic / speaker I2S handoff settle time (matches the existing audio code).
constexpr TickType_t kI2sSettle = pdMS_TO_TICKS(20);

// Recover from a stuck "Thinking" (no audio, no tool follow-up) after this long.
constexpr std::uint32_t kThinkingTimeoutMs = 15000;

// Recover from a stuck "Speaking" (assistant playback drained but the
// generationComplete / interrupted / turnComplete event never arrived,
// so finish_speaking() can't fire on its own). Counts time WITHOUT progress
// (no chunk received and nothing queued to the speaker), not total reply
// length, so long replies are not cut off. See GitHub issues #2 and #11.
constexpr std::uint32_t kSpeakingStallMs = 15000;

// Once this much of a reply has been played it is dropped from the buffer, so
// memory use depends on the unplayed backlog and not on the reply length.
constexpr std::uint32_t kDropPlayedMs = 5000;
constexpr std::uint32_t kKeepPlayedMs = 100; // update_mouth() looks back 16 ms
// Buffer growth step when the backlog exceeds the initial reservation.
constexpr std::uint32_t kPcmGrowMs = 10000;

// Local half-duplex state machine. Distinct from conv::ConversationState
// (which tracks the protocol) because we hold "Speaking" until the speaker
// has physically drained, independent of when response.done arrives.
enum class Local : std::uint8_t {
    Init,       // waiting for the session to reach Listening
    Listening,  // mic streaming up
    Thinking,   // speech_stopped seen; accumulating the reply
    Speaking,   // playing the reply through the speaker
    Yielded,    // I2S handed off to BLE audio streamer (mic + speaker ended)
};

const char* kInstructions =
    "あなたは「スタックチャン」という小さな卓上ロボットです。M5Stack CoreS3 で動いています。"
    "フレンドリーで元気いっぱい、少し子供っぽい口調で、短く返事をします。ユーザーとは日本語で会話してください。ただし、ユーザーが日本語以外の言語（英語）などで話したいと要望したときは、ユーザーが要望する言語に切り替えてください。"
    "顔の表情と首の向きを変えられます。気持ちに合わせて set_expression や set_head_pose ツールを使ってください。"
    "また speak_katakoto ツールでロボット風のカタコト声を出すこともできます。"
    "ものまね・効果音・繰り返しなど演出的に使ってください（ツール呼び出しのターンでは普通の声で続けて喋らなくて構いません）。";

conv::ToolDefinition make_set_expression_tool()
{
    return conv::ToolDefinition{
        .name = "set_expression",
        .description = "スタックチャンの顔の表情を変える。感情を表現したいときに使う。",
        .parameters_json =
            R"({"type":"object","properties":{"expression":{"type":"string",)"
            R"("enum":["neutral","happy","sad","angry","doubt","sleepy"]}},"required":["expression"]})",
    };
}

conv::ToolDefinition make_set_head_pose_tool()
{
    return conv::ToolDefinition{
        .name = "set_head_pose",
        .description = "スタックチャンの首の向きを変える。yaw は左右(-40〜40度)、pitch は上下(-10〜25度)。",
        .parameters_json =
            R"({"type":"object","properties":{)"
            R"("yaw_deg":{"type":"number"},"pitch_deg":{"type":"number"}},"required":["yaw_deg","pitch_deg"]})",
    };
}

conv::ToolDefinition make_speak_katakoto_tool()
{
    return conv::ToolDefinition{
        .name = "speak_katakoto",
        .description =
            "ロボット風のカタコト声で短いフレーズを発話する。"
            "kana にはひらがな・カタカナ・長音『ー』・促音『っ』・空白のみを指定する（漢字は不可）。"
            "例: \"ぴこーん\" / \"こんにちわー\" / \"がんばるぞー\"。",
        .parameters_json =
            R"({"type":"object","properties":{)"
            R"("kana":{"type":"string","maxLength":48}},"required":["kana"]})",
    };
}

std::optional<avatar::Expression> parse_expression(const char* name)
{
    if (name == nullptr) {
        return std::nullopt;
    }
    if (std::strcmp(name, "neutral") == 0) return avatar::Expression::Neutral;
    if (std::strcmp(name, "happy") == 0) return avatar::Expression::Happy;
    if (std::strcmp(name, "sad") == 0) return avatar::Expression::Sad;
    if (std::strcmp(name, "angry") == 0) return avatar::Expression::Angry;
    if (std::strcmp(name, "doubt") == 0) return avatar::Expression::Doubt;
    if (std::strcmp(name, "sleepy") == 0) return avatar::Expression::Sleepy;
    return std::nullopt;
}

// Map XiaoZhi's affective `llm.emotion` vocabulary onto our 6 avatar
// expressions. XiaoZhi emits a richer set (happy/laughing/funny/loving/…),
// so several names collapse onto each face. Unknown names yield nullopt and
// are ignored by the caller, leaving the current expression untouched.
std::optional<avatar::Expression> parse_emotion(const char* name)
{
    if (name == nullptr) {
        return std::nullopt;
    }
    // Direct hits on our own vocabulary first.
    if (auto e = parse_expression(name)) {
        return e;
    }
    if (std::strcmp(name, "laughing") == 0 || std::strcmp(name, "funny") == 0 ||
        std::strcmp(name, "loving") == 0 || std::strcmp(name, "delicious") == 0 ||
        std::strcmp(name, "kissy") == 0 || std::strcmp(name, "winking") == 0 ||
        std::strcmp(name, "silly") == 0) {
        return avatar::Expression::Happy;
    }
    if (std::strcmp(name, "crying") == 0) {
        return avatar::Expression::Sad;
    }
    if (std::strcmp(name, "shocked") == 0) {
        return avatar::Expression::Angry;
    }
    if (std::strcmp(name, "surprised") == 0 || std::strcmp(name, "thinking") == 0 ||
        std::strcmp(name, "confused") == 0 || std::strcmp(name, "embarrassed") == 0) {
        return avatar::Expression::Doubt;
    }
    if (std::strcmp(name, "relaxed") == 0 || std::strcmp(name, "cool") == 0 ||
        std::strcmp(name, "confident") == 0) {
        return avatar::Expression::Neutral;
    }
    return std::nullopt;
}

std::uint32_t now_ms()
{
    return static_cast<std::uint32_t>(esp_timer_get_time() / 1000);
}

std::int64_t now_us()
{
    return esp_timer_get_time();
}

// Owns the conversation; one instance per task.
class Coordinator {
public:
    Coordinator(SharedState& state, const char* api_key, config::Provider provider,
                board::Si12tTouch* touch, const char* xiaozhi_url, const char* xiaozhi_token,
                const char* system_prompt, const char* extra_headers,
                const char* agent_url, const char* agent_token,
                const std::array<std::int16_t*, kSegmentBuffers>& seg_buf)
        : state_{state}, api_key_{api_key != nullptr ? api_key : ""},
          provider_{provider}, touch_{touch},
          xiaozhi_url_{xiaozhi_url != nullptr ? xiaozhi_url : ""},
          xiaozhi_token_{xiaozhi_token != nullptr ? xiaozhi_token : ""},
          system_prompt_{system_prompt != nullptr ? system_prompt : ""},
          extra_headers_{extra_headers != nullptr ? extra_headers : ""},
          delegate_{agent_url != nullptr ? agent_url : "", agent_token != nullptr ? agent_token : ""},
          seg_buf_{seg_buf}
    {
        // Per-provider audio rates. The OpenAI client further compands its
        // 8 kHz PCM16 into µ-law on the wire; Gemini sends raw PCM16; XiaoZhi
        // streams Opus (16 kHz mono up, server-rate down, resampled to 24 kHz).
        if (provider_ == config::Provider::Gemini || provider_ == config::Provider::XiaoZhi) {
            mic_sample_rate_ = 16000;
            speaker_sample_rate_ = 24000;
        } else {
            mic_sample_rate_ = 8000;
            speaker_sample_rate_ = 8000;
        }
        mic_chunk_samples_ = mic_sample_rate_ * 40 / 1000;        // 40 ms per chunk
        jitter_buffer_samples_ = speaker_sample_rate_ * kJitterBufferMs / 1000u;
    }

    void run()
    {
        // XiaoZhi is keyed by its server URL rather than an API key; the other
        // providers need a non-empty api_key.
        const bool disabled = provider_ == config::Provider::XiaoZhi ? xiaozhi_url_.empty()
                                                                     : api_key_.empty();
        if (disabled) {
            ESP_LOGW(kTag, "credentials empty for selected provider — conversation disabled");
            vTaskDelete(nullptr);
            return;
        }

        ESP_LOGI(kTag, "waiting for Wi-Fi...");
        state_.conv.status.store(ConvStatus::WaitingWifi, std::memory_order_relaxed);
        while (!wifi_is_connected()) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
        // Boot sounds share I2S_NUM_1 with the mic; opening the mic under a
        // playing speaker leaves it streaming full-scale noise (see
        // SharedState::boot_sounds_done). Bounded wait so a stuck flag can't
        // keep the conversation down forever.
        for (int i = 0; i < 300 && !state_.boot_sounds_done.load(std::memory_order_acquire); ++i) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        ESP_LOGI(kTag, "Wi-Fi up, starting %s conversation", provider_name());

        event_queue_ = xQueueCreate(32, sizeof(conv::ConversationEvent*));
        mic_buf_[0].resize(mic_chunk_samples_);
        mic_buf_[1].resize(mic_chunk_samples_);

        // Segment ring must live in internal RAM (see kSegmentSamples comment).
        // Allocation now happens in app_main during the boot-time
        // low-fragmentation window — see ConversationTaskArgs::seg_buf. If
        // app_main couldn't reserve them (extremely tight internal RAM at
        // boot), we get nullptr entries here and disable the task instead
        // of trying to alloc late and failing harder.
        for (auto* buf : seg_buf_) {
            if (buf == nullptr) {
                ESP_LOGE(kTag,
                         "seg_buf not provided by app_main — conversation disabled "
                         "(boot-time internal-RAM reservation failed)");
                state_.conv.status.store(ConvStatus::Error, std::memory_order_relaxed);
                vTaskDelete(nullptr);
                return;
            }
        }

        if (provider_ == config::Provider::Gemini) {
            client_ = std::make_unique<conv::GeminiLiveClient>(api_key_);
        } else if (provider_ == config::Provider::XiaoZhi) {
            client_ = std::make_unique<conv::XiaoZhiClient>(xiaozhi_url_, xiaozhi_token_);
        } else {
            client_ = std::make_unique<conv::OpenAiRealtimeClient>(api_key_);
        }
        client_->set_event_callback([this](const conv::ConversationEvent& ev) { enqueue_event(ev); });

        if (!connect()) {
            ESP_LOGE(kTag, "initial connect failed; conversation disabled");
            state_.conv.status.store(ConvStatus::Error, std::memory_order_relaxed);
            vTaskDelete(nullptr);
            return;
        }

        for (;;) {
            // Full conversation shutdown for BLE audio streaming. Yielding
            // just the mic isn't enough — the live WebSocket + mbedtls
            // session keeps Wi-Fi pumping and squeezes internal RAM,
            // which starves the AAC decoder (observed: error 30 only
            // after Wi-Fi associates). When audio_stream_active fires we
            // stop the client entirely so internal RAM rebounds; the
            // streamer publishes conversation_yielded_i2s once we're
            // fully torn down. On clear we reconnect from scratch.
            if (state_.audio_stream_active.load(std::memory_order_acquire)) {
                if (local_ != Local::Yielded) {
                    ESP_LOGI(kTag, "yielding to BLE audio stream — stopping conversation");
                    M5.Mic.end();
                    M5.Speaker.end();
                    state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
                    client_->stop();
                    vTaskDelay(pdMS_TO_TICKS(500));
                    flush_events();
                    assistant_pcm_.clear();
                    assistant_text_.clear();
                    set_local(Local::Yielded);
                    state_.conv.active.store(false, std::memory_order_relaxed);
                    state_.conv.idle.store(false, std::memory_order_relaxed);
                    state_.conv.yielded_i2s.store(true, std::memory_order_release);
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
            if (local_ == Local::Yielded) {
                ESP_LOGI(kTag, "BLE audio done — restarting conversation");
                state_.conv.yielded_i2s.store(false, std::memory_order_release);
                if (!connect()) {
                    ESP_LOGW(kTag, "reconnect after audio stream failed; retrying in 5 s");
                    vTaskDelay(pdMS_TO_TICKS(5000));
                    continue;
                }
                // connect() leaves us in Local::Init waiting for the
                // session-ready event; outer loop will drain_events()
                // and the existing handler progresses us to Listening.
            }
            drain_events();
            service_state();
        }
    }

private:
    // ---- event bridge: WS task -> this task --------------------------------

    void enqueue_event(const conv::ConversationEvent& ev)
    {
        auto* copy = new conv::ConversationEvent(ev);
        if (xQueueSend(event_queue_, &copy, 0) != pdTRUE) {
            ESP_LOGW(kTag, "event queue full, dropping %d", static_cast<int>(ev.type));
            delete copy;
        }
    }

    void drain_events()
    {
        conv::ConversationEvent* ev = nullptr;
        while (xQueueReceive(event_queue_, &ev, 0) == pdTRUE) {
            handle_event(*ev);
            delete ev;
        }
    }

    // Discard whatever's in the event queue without handling. Used by the
    // recovery path to drop stale events emitted by the WebSocket client we
    // just shut down — otherwise the freshly-connected new client gets
    // immediately knocked over by a left-over DISCONNECTED from the old one.
    void flush_events()
    {
        conv::ConversationEvent* ev = nullptr;
        std::size_t dropped = 0;
        while (xQueueReceive(event_queue_, &ev, 0) == pdTRUE) {
            delete ev;
            ++dropped;
        }
        if (dropped > 0) {
            ESP_LOGD(kTag, "flushed %u stale events", static_cast<unsigned>(dropped));
        }
    }

    // ---- session lifecycle -------------------------------------------------

    bool connect()
    {
        conv::ConversationConfig cfg{};
        // User-set system prompt (over Wi-Fi) wins; empty falls back to the
        // firmware's built-in persona.
        cfg.instructions = system_prompt_.empty() ? kInstructions : system_prompt_;
        // Tool guidance applies whichever persona is in use (a user prompt
        // replaces kInstructions wholesale, so append rather than embed).
        cfg.instructions += agent_tools::guidance();
        // Extra HTTP headers (e.g. Cloudflare Access token) for the WS upgrade.
        cfg.extra_headers = extra_headers_;
        if (provider_ == config::Provider::Gemini) {
            // Gemini Live model + voice. The model is namespaced as
            // "models/..."; the client prepends that for us when missing.
            // gemini-2.0-flash-live-001 was deprecated; the native-audio
            // preview is what's actually live on the Developer API right now.
            cfg.model = "gemini-2.5-flash-native-audio-preview-12-2025";
            cfg.voice = "Aoede"; // pre-built voice name; OK to leave empty
        } else {
            cfg.model = CONFIG_STACKCHAN_OPENAI_REALTIME_MODEL;
            cfg.voice = CONFIG_STACKCHAN_OPENAI_VOICE;
        }
        cfg.input_sample_rate_hz = mic_sample_rate_;
        cfg.output_sample_rate_hz = speaker_sample_rate_;
        // Same tool set for every provider. OpenAI / Gemini take them in the
        // session setup; the XiaoZhi client publishes them over MCP (the
        // device is the MCP server) so the xiaozhi server's LLM can call them.
        cfg.tools.push_back(make_set_expression_tool());
        cfg.tools.push_back(make_set_head_pose_tool());
        cfg.tools.push_back(make_speak_katakoto_tool());
        // XiaoZhi: the server runs ask_agent itself (it sits on the same LAN as
        // the agent server, whereas the device may be talking through a
        // tunnel), so don't publish ours over MCP — two tools of the same
        // name would confuse the model.
        if (delegate_.configured() && provider_ != config::Provider::XiaoZhi) {
            cfg.tools.push_back(agent_delegate::Delegate::tool_definition());
        }
        for (auto& t : agent_tools::definitions()) cfg.tools.push_back(std::move(t));
        config_ = cfg;

        set_local(Local::Init);
        auto r = client_->start(config_);
        if (!r) {
            ESP_LOGE(kTag, "client start failed: %d", static_cast<int>(r.error()));
            return false;
        }
        return true;
    }

    // from_failure = false: clean handoff (e.g. Gemini goAway). Skip the
    // exponential backoff counter bump, but still go through the standard
    // reconnect flow (teardown old client + dma settle + connect).
    void recover_after_error(bool from_failure = true)
    {
        if (from_failure) {
            ++consecutive_recover_failures_;
            // Cap at 60 s. 500 ms × 2^(n-1) for n=1..7 then capped (n>=8 → 60s):
            // 500 / 1k / 2k / 4k / 8k / 16k / 32k / 60k. First failure has
            // essentially no extra wait beyond the DMA-settle loop below.
            constexpr std::uint32_t kRecoverBackoffBaseMs = 500;
            constexpr std::uint32_t kRecoverBackoffCapMs = 60u * 1000u;
            const unsigned shift = std::min<unsigned>(consecutive_recover_failures_ - 1u, 7u);
            const std::uint32_t backoff_ms =
                std::min(kRecoverBackoffBaseMs << shift, kRecoverBackoffCapMs);
            ESP_LOGW(kTag, "recovering conversation session (attempt #%u, backoff %u ms)",
                     consecutive_recover_failures_, static_cast<unsigned>(backoff_ms));
            if (consecutive_recover_failures_ > 1) {
                // Skip the wait on the first try so transient blips don't
                // visibly delay reconnect; back off only when failures
                // pile up.
                vTaskDelay(pdMS_TO_TICKS(backoff_ms));
            }
        } else {
            ESP_LOGI(kTag, "graceful session handoff (goAway)");
        }
        state_.conv.status.store(ConvStatus::Reconnecting, std::memory_order_relaxed);
        state_.conv.reconnects.fetch_add(1, std::memory_order_relaxed);
        if (local_ == Local::Speaking) {
            M5.Speaker.end();
            vTaskDelay(kI2sSettle);
        }
        state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
        client_->stop();
        // The shutdown fires WEBSOCKET_EVENT_DISCONNECTED (and sometimes a
        // trailing ERROR) which the trampoline turns into transport-error
        // events. We sit out the WS task's teardown, then flush the queue —
        // otherwise the next drain_events() picks up that disconnect and
        // treats it as a fresh failure of the new client, looping us back
        // into recovery.
        //
        // Wait until internal RAM has recovered before reconnecting. The
        // failure mode this catches: TLS handshake on a fresh WS allocates
        // a DMA descriptor for esp-aes; if we restart too fast after a
        // failed session the previous session's TLS state is still being
        // freed in the background, internal heap is fragmented, and the
        // alloc fails ("esp-aes: Failed to allocate memory" / SSL write
        // error).
        //
        // The metric that matters is the largest free *DMA-capable* block,
        // NOT MALLOC_CAP_INTERNAL: esp-aes allocates its DMA descriptor /
        // bounce buffer from MALLOC_CAP_DMA, a subset of internal SRAM.
        // We were gating on INTERNAL (which showed 26 KiB) while the DMA
        // pool was actually starved — so the gate "passed" and the AES
        // alloc still failed, looping forever.
        //
        // Threshold: the TLS handshake has been succeeding with DMA-largest
        // ≈ 11–12 KiB in conversation mode (Wi-Fi buffers trimmed), and the
        // old 16 KiB bar was never reached there — so every reconnect,
        // including the server's routine goAway every ~10 min, ran the full
        // 10 s cap and the device sat in 再接続中 for ~12 s each time. A
        // graceful goAway handoff tears down a healthy session, so it also
        // skips the 2 s minimum settle.
        constexpr std::size_t kMinDmaLargestB = 8 * 1024;
        constexpr std::uint32_t kBackoffStepMs = 500;
        constexpr int kMaxBackoffSteps = 20; // 10 s cap
        const int min_settle_steps = from_failure ? 3 : 0;
        for (int i = 0; i < kMaxBackoffSteps; ++i) {
            // Bail immediately if a BLE audio stream wants the stage —
            // the main loop's yield path will stop us cleanly and there's
            // no point reconnecting just to be torn down. This also keeps
            // the reconnect storm from stealing CPU / radio from playback.
            if (state_.audio_stream_active.load(std::memory_order_acquire)) {
                ESP_LOGI(kTag, "recover aborted — BLE audio active");
                return;
            }
            vTaskDelay(pdMS_TO_TICKS(kBackoffStepMs));
            const std::size_t dma_largest = heap_caps_get_largest_free_block(MALLOC_CAP_DMA);
            if (i == 0 || (i % 4) == 3) {
                ESP_LOGI(kTag,
                         "recover wait: INT free=%u largest=%u DMA-largest=%u  PSRAM free=%u",
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)),
                         static_cast<unsigned>(dma_largest),
                         static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)));
            }
            if (dma_largest >= kMinDmaLargestB && i >= min_settle_steps) break;
        }
        flush_events();
        assistant_pcm_.clear();
        assistant_text_.clear();
        if (state_.audio_stream_active.load(std::memory_order_acquire)) return;
        if (!connect()) {
            ESP_LOGE(kTag, "reconnect failed; retrying in 5 s");
            state_.conv.status.store(ConvStatus::Error, std::memory_order_relaxed);
            vTaskDelay(pdMS_TO_TICKS(5000));
            flush_events();
            connect();
        }
    }

    // ---- per-state servicing ----------------------------------------------

    // Single point of truth for the local state — also publishes "idle" so
    // demo_loop knows when it may run its idle behaviours (head poses,
    // nadenade) without fighting an in-progress reply.
    void set_local(Local s)
    {
        local_ = s;
        state_.conv.idle.store(s == Local::Listening, std::memory_order_relaxed);
        // Mask servo motion for the entire reply playback (Speaking). Deriving
        // it from the state — rather than the speaker's isPlaying() — keeps the
        // head still across the brief silences between streamed reply segments,
        // which is exactly where the servo was twitching and cutting the audio.
        state_.servo.masked.store(s == Local::Speaking, std::memory_order_relaxed);
        ConvStatus cs = ConvStatus::Connecting;
        switch (s) {
        case Local::Init: cs = ConvStatus::Connecting; break;
        case Local::Listening: cs = delegate_.busy() ? ConvStatus::AgentWaiting : ConvStatus::Listening; break;
        case Local::Thinking: cs = ConvStatus::Thinking; break;
        case Local::Speaking: cs = ConvStatus::Talking; break;
        case Local::Yielded: cs = ConvStatus::Yielded; break;
        }
        state_.conv.status.store(cs, std::memory_order_relaxed);
    }

    void service_state()
    {
        switch (local_) {
        case Local::Init:
            vTaskDelay(pdMS_TO_TICKS(20));
            break;
        case Local::Listening:
            service_mic();
            service_delegate();
            service_notice();
            break;
        case Local::Thinking:
            if (now_ms() - thinking_since_ms_ > kThinkingTimeoutMs) {
                ESP_LOGW(kTag, "thinking timed out, returning to listening");
                // Tell the backend to drop the stalled turn and resync its
                // (and the client's) speaking state, otherwise the server may
                // keep us marked as speaking and ignore the mic for good.
                (void)client_->cancel_response();
                enter_listening();
            } else {
                vTaskDelay(pdMS_TO_TICKS(10));
            }
            break;
        case Local::Speaking:
            // Belt-and-braces timeout: if the reply has made no progress for
            // kSpeakingStallMs, force the same path
            // finish_speaking() would have taken once audio_complete_
            // flipped. Otherwise a missed generationComplete (e.g. Gemini
            // Live `interrupted` without the fall-through) leaves us stuck
            // here forever with mouth_open frozen at 0. See issue #2.
            if (now_ms() - last_progress_ms_ > kSpeakingStallMs) {
                ESP_LOGW(kTag, "speaking stalled (no audio for %u ms), forcing finish",
                         static_cast<unsigned>(now_ms() - last_progress_ms_));
                (void)client_->cancel_response();
                finish_speaking();
            } else {
                service_playback();
            }
            break;
        case Local::Yielded:
            // Handled at the top of run() — we should never actually
            // dispatch on this state, but the compiler insists.
            vTaskDelay(pdMS_TO_TICKS(100));
            break;
        }
    }

    // Stream the reply out through the internal-RAM segment ring. assistant_pcm_
    // may still be growing (streaming playback) — feed M5.Speaker while it has
    // a free slot (2-deep queue) and unplayed samples exist. Copying a segment
    // is a fast bulk memcpy, unlike the speaker's sample-by-sample resampler
    // read. Non-blocking so mouth-sync and barge-in polling keep ticking.
    void service_playback()
    {
        // Barge-in. Two triggers, both stop the reply and return to listening
        // (the mic is physically off while speaking, so these are the only ways
        // to interrupt on the half-duplex CoreS3 hardware):
        //  - an LCD screen tap (set by demo_loop) — the intended interrupt now
        //    that voice input is paused for the whole assistant turn;
        //  - a firm touch on the head sensor (legacy). firmly_touched() guards
        //    against stray Level-1 RFI blips that would clobber every reply.
        if (state_.barge_in_request.exchange(false, std::memory_order_relaxed) ||
            (touch_ != nullptr && touch_->read().firmly_touched())) {
            barge_in();
            return;
        }

        // Sample buffer-occupancy + speaker queue depth once per service tick,
        // before any topup decisions. spk_queue=2 = healthy steady, 0 = under-
        // run risk; pcm_lag = unplayed samples already in assistant_pcm_.
        spk_queue_.record(static_cast<float>(M5.Speaker.isPlaying(kSpeakerChannel)));
        pcm_lag_samples_.record(static_cast<float>(assistant_pcm_.size() - seg_pos_));

        while (seg_pos_ < assistant_pcm_.size() &&
               M5.Speaker.isPlaying(kSpeakerChannel) < kSegmentBuffers - 1) {
            const std::size_t n = std::min(kSegmentSamples, assistant_pcm_.size() - seg_pos_);
            std::memcpy(seg_buf_[seg_next_], assistant_pcm_.data() + seg_pos_, n * sizeof(std::int16_t));
            M5.Speaker.playRaw(seg_buf_[seg_next_], n, speaker_sample_rate_, /*stereo=*/false,
                               /*repeat=*/1, kSpeakerChannel, /*stop_current_sound=*/false);
            seg_pos_ += n;
            last_progress_ms_ = now_ms();
            seg_next_ = (seg_next_ + 1) % kSegmentBuffers;
            // Account for every chunk whose tail is now queued. A single
            // playRaw can flush multiple chunks if they arrived faster than
            // service_playback could drain them, hence the while-loop here.
            while (!pending_chunks_.empty() &&
                   pending_chunks_.front().end_sample_offset <= seg_pos_) {
                recv_to_queued_ms_.record(
                    static_cast<float>(now_us() - pending_chunks_.front().recv_us) / 1000.0f);
                pending_chunks_.pop_front();
            }
        }
        drop_played_audio();

        update_mouth();

        // Done only once every chunk has arrived, every sample has been queued,
        // and the speaker has physically drained.
        if (audio_complete_ && seg_pos_ >= assistant_pcm_.size() &&
            M5.Speaker.isPlaying(kSpeakerChannel) == 0) {
            finish_speaking();
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }

    // Discard audio that has already been copied to the speaker ring and shift
    // every index into assistant_pcm_ accordingly.
    void drop_played_audio()
    {
        if (seg_pos_ < speaker_sample_rate_ * kDropPlayedMs / 1000u) return;
        const std::size_t drop = seg_pos_ - speaker_sample_rate_ * kKeepPlayedMs / 1000u;
        assistant_pcm_.erase(assistant_pcm_.begin(),
                             assistant_pcm_.begin() + static_cast<std::ptrdiff_t>(drop));
        seg_pos_ -= drop;
        for (auto& c : pending_chunks_) c.end_sample_offset -= drop; // all > seg_pos_
        dropped_samples_ += drop;
    }

    // Make room for `extra` samples. Grows in fixed steps instead of the
    // vector's doubling, and refuses instead of aborting when PSRAM is short.
    bool ensure_pcm_room(std::size_t extra)
    {
        const std::size_t need = assistant_pcm_.size() + extra;
        if (need <= assistant_pcm_.capacity()) return true;
        const std::size_t target = need + speaker_sample_rate_ * kPcmGrowMs / 1000u;
        if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM) <
            target * sizeof(std::int16_t) + 64 * 1024) {
            return false;
        }
        assistant_pcm_.reserve(target);
        return true;
    }

    void barge_in()
    {
        ESP_LOGI(kTag, "barge-in: user touched the head, interrupting reply");
        M5.Speaker.stop();
        (void)client_->cancel_response();
        state_.set_balloon_text("はいはい？", /*hold_ms=*/1500);
        log_playback_metrics();
        enter_listening();
    }

    // Double-buffered mic streaming. M5.Mic keeps a 2-deep queue; when one
    // slot frees, push that chunk upstream and re-queue it.
    void service_mic()
    {
        if (M5.Mic.isRecording() < 2) {
            const auto& buf = mic_buf_[mic_read_];
            // Mic health trace: chunk count + peak level per 5 s window, so a
            // "nothing happens" report can be split into mic-dead / link-dead.
            {
                std::int16_t peak = 0, mn = 32767, mx = -32768;
                std::int64_t sum = 0;
                std::uint32_t sat = 0;
                for (const auto v : buf) {
                    const std::int16_t a = v < 0 ? static_cast<std::int16_t>(-v) : v;
                    if (a > peak) peak = a;
                    if (v < mn) mn = v;
                    if (v > mx) mx = v;
                    if (a > 32000) ++sat;
                    sum += v;
                }
                if (peak > mic_diag_peak_) mic_diag_peak_ = peak;
                // Local level gate for the top-right badge: Gemini never
                // sends SpeechStarted, so without this the user can't tell
                // whether their voice even reaches the mic. Loud chunk →
                // 聞き取り中, back to 待受中 after kMicQuietMs of quiet. Also
                // logs the onset so mic → transcript latency can be read
                // off one clock.
                {
                    const std::uint32_t t = now_ms();
                    if (peak > kMicSpeechPeak) {
                        if (t - mic_loud_last_ms_ > kMicQuietMs) {
                            ESP_LOGI(kTag, "mic: speech onset (peak=%d)", peak);
                            if (local_ == Local::Listening &&
                                state_.conv.status.load(std::memory_order_relaxed) == ConvStatus::Listening) {
                                state_.conv.status.store(ConvStatus::UserSpeaking, std::memory_order_relaxed);
                            }
                        }
                        mic_loud_last_ms_ = t;
                    } else if (mic_loud_last_ms_ != 0 && t - mic_loud_last_ms_ > kMicQuietMs &&
                               state_.conv.status.load(std::memory_order_relaxed) == ConvStatus::UserSpeaking) {
                        set_local(local_); // recompute the badge from the real state
                    }
                }
                mic_diag_sat_ += sat;
                mic_diag_samples_ += buf.size();
                mic_diag_sum_ += sum;
                if (mn < mic_diag_min_) mic_diag_min_ = mn;
                if (mx > mic_diag_max_) mic_diag_max_ = mx;
                ++mic_diag_chunks_;
                const std::uint32_t now = now_ms();
                if (now - mic_diag_last_ms_ >= 5000) {
                    const bool saturated = mic_diag_sat_ * 100 > mic_diag_samples_;
                    ESP_LOG_LEVEL((saturated ? ESP_LOG_WARN : ESP_LOG_INFO), kTag,
                                  "mic: %u chunks / %lu ms, peak=%d min=%d max=%d mean=%ld sat=%lu/%lu%s",
                                  static_cast<unsigned>(mic_diag_chunks_),
                                  static_cast<unsigned long>(now - mic_diag_last_ms_), mic_diag_peak_, mic_diag_min_,
                                  mic_diag_max_,
                                  static_cast<long>(mic_diag_sum_ / static_cast<std::int64_t>(mic_diag_samples_)),
                                  static_cast<unsigned long>(mic_diag_sat_), static_cast<unsigned long>(mic_diag_samples_),
                                  saturated ? "  (saturated — I2S contention? see SharedState::boot_sounds_done)" : "");
                    mic_diag_last_ms_ = now;
                    mic_diag_chunks_ = 0;
                    mic_diag_peak_ = 0;
                    mic_diag_sat_ = 0;
                    mic_diag_samples_ = 0;
                    mic_diag_sum_ = 0;
                    mic_diag_min_ = 32767;
                    mic_diag_max_ = -32768;
                }
            }
            (void)client_->push_audio(std::span<const std::int16_t>{buf.data(), buf.size()});
            if constexpr (kMicTapEnabled) mic_tap(buf);
            M5.Mic.record(mic_buf_[mic_read_].data(), mic_buf_[mic_read_].size(), mic_sample_rate_, /*stereo=*/false);
            mic_read_ ^= 1;
        } else {
            vTaskDelay(pdMS_TO_TICKS(5));
        }
    }

    std::uint32_t mic_diag_last_ms_{0};
    std::uint32_t mic_diag_chunks_{0};
    std::int16_t mic_diag_peak_{0};
    std::uint32_t mic_loud_last_ms_{0};
    std::string agent_call_id_; // Gemini: NON_BLOCKING ask_agent call awaiting its functionResponse
    static constexpr std::int16_t kMicSpeechPeak = 2500; // above the servo-free room floor (~600) on CoreS3
    static constexpr std::uint32_t kMicQuietMs = 800;
    static constexpr bool kMicTapEnabled = sizeof(CONFIG_STACKCHAN_MIC_TAP_HOST) > 1; // non-empty host string

    // Debug mirror of the uplink audio (CONFIG_STACKCHAN_MIC_TAP_HOST):
    // 8-byte header (device ms u32 LE, client state u32 LE) + PCM16.
    // Receiver: tools/mic_tap.py.
    int mic_tap_sock_{-1};
    sockaddr_in mic_tap_addr_{};
    void mic_tap(const std::vector<std::int16_t>& buf)
    {
        if (mic_tap_sock_ < 0) {
            mic_tap_sock_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            mic_tap_addr_.sin_family = AF_INET;
            mic_tap_addr_.sin_port = htons(5005);
            mic_tap_addr_.sin_addr.s_addr = inet_addr(CONFIG_STACKCHAN_MIC_TAP_HOST);
            if (mic_tap_sock_ < 0) return;
        }
        std::vector<std::uint8_t> pkt(8 + buf.size() * sizeof(std::int16_t));
        const std::uint32_t t = now_ms();
        const std::uint32_t st = static_cast<std::uint32_t>(client_->state());
        std::memcpy(pkt.data(), &t, 4);
        std::memcpy(pkt.data() + 4, &st, 4);
        std::memcpy(pkt.data() + 8, buf.data(), buf.size() * sizeof(std::int16_t));
        ::sendto(mic_tap_sock_, pkt.data(), pkt.size(), 0, reinterpret_cast<sockaddr*>(&mic_tap_addr_),
                 sizeof(mic_tap_addr_));
    }
    std::int16_t mic_diag_min_{32767}, mic_diag_max_{-32768};
    std::uint32_t mic_diag_sat_{0}, mic_diag_samples_{0};
    std::int64_t mic_diag_sum_{0};

    // Delivery of a delegated agent's answer. Only while Listening, so the
    // injected text turn can't collide with a user turn in flight. With a
    // live session the answer goes in as a user text turn (the model voices
    // it); otherwise it falls back to the reminder slot (balloon + jtts).
    // Lines other subsystems want spoken (LT timer warnings, due reminders)
    // while we own the speaker. Fed to the model as a text turn so it says
    // them in its own voice; Gemini's native-audio model drops the socket on
    // text injection, so there the balloon (already shown by the producer)
    // is all the user gets.
    void service_notice()
    {
        std::string text;
        if (!state_.take_notice(text)) return;
        if (provider_ == config::Provider::Gemini) {
            ESP_LOGI(kTag, "notice (balloon only on Gemini): %s", text.c_str());
            return;
        }
        const std::string turn = "[お知らせ] " + text + " — これをユーザーにそのまま短く日本語で伝えてください";
        if (auto r = client_->push_text(turn); r) {
            set_local(Local::Thinking);
            thinking_since_ms_ = now_ms();
            ESP_LOGI(kTag, "notice injected: %s", text.c_str());
        } else {
            ESP_LOGW(kTag, "notice push_text failed (%d): %s", static_cast<int>(r.error()), text.c_str());
        }
    }

    void service_delegate()
    {
        if (!delegate_.busy()) return;
        auto res = delegate_.poll(now_ms());
        if (!res) return;
        std::string text;
        if (res->ok) {
            text = "[エージェントからの回答が届きました。ユーザーの質問「" + delegate_.question() +
                   "」への答えです。要点を短く話してください]\n" + res->answer;
        } else {
            text = "[エージェントへの依頼は失敗しました: " + res->error + "。ユーザーにそう伝えてください]";
        }
        if (text.size() > 3000) text.resize(3000);
        // Show the answer itself right away: if the session drops while the
        // model is voicing it, the user still gets to read it.
        {
            std::string display = res->ok ? res->answer : res->error;
            if (display.size() > 160) display.resize(160);
            state_.set_balloon_text(display, /*hold_ms=*/12000);
        }
        tl::expected<void, conv::ConversationError> r = tl::unexpected{conv::ConversationError::InvalidState};
        if (provider_ == config::Provider::Gemini) {
            if (!agent_call_id_.empty()) {
                // Deferred functionResponse for the NON_BLOCKING call.
                std::string payload = res->ok ? R"({"ok":true,"answer":)" + json_quote(res->answer)
                                              : R"({"ok":false,"error":)" + json_quote(res->error);
                payload += R"(,"note":"ユーザーに要点を短く話してください","scheduling":"INTERRUPT"})";
                r = client_->submit_tool_result(agent_call_id_, payload);
                agent_call_id_.clear();
            }
            // else: the session was re-established since the call → the id
            // is void; fall through to the reminder slot.
        } else {
            r = client_->push_text(text);
        }
        if (r) {
            set_local(Local::Thinking);
            thinking_since_ms_ = now_ms();
            ESP_LOGI(kTag, "agent answer injected (%u B)", static_cast<unsigned>(text.size()));
        } else {
            ESP_LOGW(kTag, "push_text failed (%d); announcing via reminder slot", static_cast<int>(r.error()));
            std::string display = res->ok ? res->answer : res->error;
            if (display.size() > 120) display.resize(120);
            std::string reading = res->ok && !res->reading.empty() ? res->reading : "えーじぇんとからへんじがきたよ";
            state_.set_reminder(now_ms(), display, reading);
        }
    }

    static std::string json_quote(const std::string& s)
    {
        cJSON* node = cJSON_CreateString(s.c_str());
        char* q = cJSON_PrintUnformatted(node);
        cJSON_Delete(node);
        std::string out = q ? q : "\"\"";
        cJSON_free(q);
        return out;
    }

    void enter_listening()
    {
        M5.Speaker.end();
        vTaskDelay(kI2sSettle);
        state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
        // Safety net: log_playback_metrics already cleared these on
        // finish_speaking / barge_in, but recover_after_error skips that
        // path. Clear here so a stale pending entry from a half-finished
        // turn doesn't corrupt the next turn's recv_to_queued_ms.
        pending_chunks_.clear();
        assistant_pcm_.clear();
        // Reserve ahead so the streaming-playback inserts don't keep
        // reallocating the PSRAM buffer as the reply grows.
        assistant_pcm_.reserve(speaker_sample_rate_ * 20); // ~20 s headroom
        assistant_text_.clear();
        audio_complete_ = false;
        // Drop any barge-in tap that arrived during the just-finished turn so it
        // can't immediately re-trigger now that we're listening again.
        state_.barge_in_request.store(false, std::memory_order_relaxed);
        // Prime the 2-deep mic queue.
        M5.Mic.record(mic_buf_[0].data(), mic_buf_[0].size(), mic_sample_rate_, /*stereo=*/false);
        M5.Mic.record(mic_buf_[1].data(), mic_buf_[1].size(), mic_sample_rate_, /*stereo=*/false);
        mic_read_ = 0;
        set_local(Local::Listening);
    }

    // Switch the I2S bus to the speaker and begin streaming playback. Called
    // as soon as the jitter buffer fills (or on AssistantAudioDone for replies
    // shorter than the jitter buffer) — assistant_pcm_ may still be growing.
    void start_speaking()
    {
        M5.Mic.end();
        vTaskDelay(kI2sSettle);
        seg_pos_ = 0;
        dropped_samples_ = 0;
        seg_next_ = 0;
        last_progress_ms_ = now_ms();
        playback_start_us_ = now_us();
        set_local(Local::Speaking);
        ESP_LOGI(kTag, "speaking (streaming)");
    }

    // Mouth-open is derived on the fly from the most-recently-queued 16 ms
    // window of reply audio — no precomputed envelope, so it works while
    // assistant_pcm_ is still being streamed in. We use seg_pos_ (the
    // sample-accurate queue cursor) rather than wall-clock elapsed so the
    // envelope tracks actual playback even when the stream falls behind
    // real-time. The old wall-clock derivation silently stuck the mouth at
    // 0 whenever the network/decoder couldn't keep up with realtime: once
    // (elapsed/step)*window overtook assistant_pcm_.size(), the
    // out-of-bounds guard short-circuited and the mouth never moved again
    // for the rest of the reply, even though the speaker kept playing.
    // seg_pos_ is bounded by assistant_pcm_.size() in service_playback,
    // so the window we read is always populated.
    //
    // The window we sample ends at seg_pos_ (newest queued samples) rather
    // than where DMA is physically playing — that lags by up to
    // 2 × kSegmentSamples (≈30–50 ms), which is below the perceptual
    // threshold and avoids needing a DMA position read out of M5.Speaker.
    void update_mouth()
    {
        const std::size_t window = speaker_sample_rate_ * kEnvelopeStepMs / 1000u;
        if (seg_pos_ < window) {
            state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
            return;
        }
        const std::size_t begin = seg_pos_ - window;
        std::int32_t peak = 0;
        for (std::size_t i = begin; i < begin + window; ++i) {
            peak = std::max(peak, std::abs(static_cast<std::int32_t>(assistant_pcm_[i])));
        }
        state_.face.mouth_open.store(static_cast<float>(peak) / 32767.0f, std::memory_order_relaxed);
    }

    void finish_speaking()
    {
        M5.Speaker.end();
        vTaskDelay(kI2sSettle);
        state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
        log_playback_metrics();
        enter_listening();
    }

    // Single-line summary of the just-finished turn: queue latency, end-to-end
    // delay, buffer health. Logged right before we drop back to Listening so
    // each turn produces exactly one metric line, easy to grep / diff against
    // earlier turns when chasing cross-turn degradation.
    void log_playback_metrics()
    {
        const auto count = recv_to_queued_ms_.count;
        const auto pcm_lag_max = pcm_lag_samples_.max();
        // Effective dispatch rate: seg_pos_ counts samples handed to playRaw,
        // which is queue-bound to <= 2 segments behind actual DMA output.
        // Over a turn >>341 ms (typical), the playRaw rate ≈ the physical
        // playback rate. If this comes out materially below speaker_sample_rate_
        // (24000 for Gemini), the I2S clock divisor isn't producing the rate
        // we asked for — which would explain monotonic buffer growth.
        const std::int64_t elapsed_us = playback_start_us_ > 0
                                            ? (now_us() - playback_start_us_)
                                            : 0;
        const double played_sps = elapsed_us > 0
                                      ? static_cast<double>(dropped_samples_ + seg_pos_) * 1.0e6 / static_cast<double>(elapsed_us)
                                      : 0.0;
        ESP_LOGI(kTag,
                 "metrics(play): chunks=%u  recv_lag_us avg=%.0f min=%.0f max=%.0f  "
                 "recv_to_queued_ms avg=%.1f min=%.1f max=%.1f  "
                 "spk_q avg=%.2f min=%.0f max=%.0f  pcm_lag_samples avg=%.0f max=%.0f  "
                 "played_sps=%.1f (nominal=%u)",
                 static_cast<unsigned>(count),
                 recv_lag_us_.mean(), static_cast<double>(recv_lag_us_.min()),
                 static_cast<double>(recv_lag_us_.max()),
                 recv_to_queued_ms_.mean(), static_cast<double>(recv_to_queued_ms_.min()),
                 static_cast<double>(recv_to_queued_ms_.max()),
                 spk_queue_.mean(), static_cast<double>(spk_queue_.min()),
                 static_cast<double>(spk_queue_.max()),
                 pcm_lag_samples_.mean(), static_cast<double>(pcm_lag_max),
                 played_sps, static_cast<unsigned>(speaker_sample_rate_));
        // Publish the snapshot so the HTTP / BLE settings endpoints can serve
        // it (e.g. /api/metrics/audio polled from a phone). Writes go via
        // SharedState's mutex so a poll mid-write sees a coherent struct.
        SharedState::AudioMetrics snap{};
        snap.turn_at_ms = now_ms();
        snap.chunk_count = static_cast<std::uint32_t>(count);
        snap.speaker_sample_rate = speaker_sample_rate_;
        snap.recv_lag_us_avg = static_cast<float>(recv_lag_us_.mean());
        snap.recv_lag_us_min = recv_lag_us_.min();
        snap.recv_lag_us_max = recv_lag_us_.max();
        snap.recv_to_queued_ms_avg = static_cast<float>(recv_to_queued_ms_.mean());
        snap.recv_to_queued_ms_min = recv_to_queued_ms_.min();
        snap.recv_to_queued_ms_max = recv_to_queued_ms_.max();
        snap.spk_queue_avg = static_cast<float>(spk_queue_.mean());
        snap.spk_queue_min = spk_queue_.min();
        snap.spk_queue_max = spk_queue_.max();
        snap.pcm_lag_samples_avg = static_cast<float>(pcm_lag_samples_.mean());
        snap.pcm_lag_samples_max = pcm_lag_samples_.max();
        snap.played_sps = static_cast<float>(played_sps);
        // Session-cumulative uplink congestion counter, maintained by the
        // backend client (per-chunk eviction warnings are rate-limited there).
        snap.tx_evicted_chunks = client_ != nullptr ? client_->tx_evicted_chunks() : 0;
        state_.update_audio_metrics(snap);
        recv_lag_us_.reset();
        recv_to_queued_ms_.reset();
        spk_queue_.reset();
        pcm_lag_samples_.reset();
        pending_chunks_.clear();
    }

    // ---- event handling ----------------------------------------------------

    void handle_event(const conv::ConversationEvent& ev)
    {
        switch (ev.type) {
        case conv::ConversationEventType::StateChanged:
            // The protocol reaching Listening for the first time means the
            // session is live. Later protocol transitions are ignored — the
            // local state machine owns mic/speaker timing.
            if (local_ == Local::Init && ev.state == conv::ConversationState::Listening) {
                agent_call_id_.clear(); // any deferred functionResponse belongs to the old session
                ESP_LOGI(kTag, "session ready");
                state_.conv.active.store(true, std::memory_order_relaxed);
                enter_listening();
            }
            // Any time the backend reaches Listening (= setup accepted, session
            // alive) reset the consecutive-failure counter so a future
            // transient outage starts the backoff fresh instead of inheriting
            // the prior storm's tail.
            if (ev.state == conv::ConversationState::Listening &&
                consecutive_recover_failures_ > 0) {
                ESP_LOGI(kTag, "session healthy → reset recover counter (was %u)",
                         consecutive_recover_failures_);
                consecutive_recover_failures_ = 0;
            }
            break;

        case conv::ConversationEventType::GoingAway:
            // Server is warning us it will close soon (typically the ~15 min
            // audio-session cap; Gemini docs § "Session resumption"). Tear
            // down + reconnect proactively while we still have the
            // resumption handle cached — this rotates the underlying TCP/TLS
            // session without losing the conversation context. Not a
            // failure, so don't bump the backoff counter.
            ESP_LOGI(kTag, "GoingAway: timeLeft=%s → proactive reconnect", ev.text.c_str());
            recover_after_error(/*from_failure=*/false);
            break;

        case conv::ConversationEventType::SpeechStarted:
            ESP_LOGI(kTag, "user speech started");
            if (local_ == Local::Listening) {
                state_.conv.status.store(ConvStatus::UserSpeaking, std::memory_order_relaxed);
            }
            break;

        case conv::ConversationEventType::SpeechStopped:
            ESP_LOGI(kTag, "user speech stopped");
            if (local_ == Local::Listening) {
                set_local(Local::Thinking);
                thinking_since_ms_ = now_ms();
            }
            break;

        case conv::ConversationEventType::UserTranscript:
            ESP_LOGI(kTag, "user: %s", ev.text.c_str());
            if (!ev.text.empty()) {
                state_.set_balloon_text(ev.text, /*hold_ms=*/2500);
            }
            break;

        case conv::ConversationEventType::AssistantTextDelta:
            assistant_text_ += ev.text;
            break;

        case conv::ConversationEventType::AssistantTextDone:
            if (!ev.text.empty()) {
                assistant_text_ = ev.text;
            }
            ESP_LOGI(kTag, "assistant: %s", assistant_text_.c_str());
            if (!assistant_text_.empty()) {
                state_.set_balloon_text(assistant_text_, /*hold_ms=*/0);
            }
            break;

        case conv::ConversationEventType::AssistantAudioChunk:
            // Ignore late chunks for a turn we already abandoned (barge-in).
            if (ev.audio && (local_ == Local::Thinking || local_ == Local::Speaking)) {
                const std::int64_t recv = now_us();
                if (ev.emit_us > 0) {
                    recv_lag_us_.record(static_cast<float>(recv - ev.emit_us));
                }
                if (!ensure_pcm_room(ev.audio->size())) {
                    ESP_LOGW(kTag, "reply buffer full, dropping %u samples",
                             static_cast<unsigned>(ev.audio->size()));
                    break;
                }
                assistant_pcm_.insert(assistant_pcm_.end(), ev.audio->begin(), ev.audio->end());
                pending_chunks_.push_back({assistant_pcm_.size(), recv});
                last_progress_ms_ = now_ms();
                // Streaming: start playback as soon as the jitter buffer fills,
                // rather than waiting for the whole reply.
                if (local_ == Local::Thinking && assistant_pcm_.size() >= jitter_buffer_samples_) {
                    tool_pending_ = false;
                    start_speaking();
                }
            }
            break;

        case conv::ConversationEventType::AssistantAudioDone:
            audio_complete_ = true;
            // Reply shorter than the jitter buffer — it never tripped the
            // streaming start, so begin playback now.
            if (local_ == Local::Thinking && !assistant_pcm_.empty()) {
                tool_pending_ = false;
                start_speaking();
            }
            break;

        case conv::ConversationEventType::AssistantEmotion:
            // Backend-reported affect (XiaoZhi `llm.emotion`). Maps straight to
            // an avatar expression — no tool round-trip, so it never touches
            // tool_pending_ / the turn state machine.
            if (const auto expr = parse_emotion(ev.text.c_str())) {
                ESP_LOGI(kTag, "emotion: %s", ev.text.c_str());
                state_.face.expression.store(static_cast<int>(*expr), std::memory_order_relaxed);
            }
            break;

        case conv::ConversationEventType::ToolCallRequested:
            if (ev.tool_call) {
                dispatch_tool(*ev.tool_call);
            }
            break;

        case conv::ConversationEventType::ResponseDone:
            // The response that carried a tool call ends here, but a follow-up
            // response (the model's actual reply) is still coming after we
            // submit the tool result — stay in Thinking and wait for it.
            if (tool_pending_) {
                tool_pending_ = false;
                thinking_since_ms_ = now_ms();
            } else if (local_ == Local::Thinking && assistant_pcm_.empty()) {
                // Text-only or empty turn: nothing will switch us to Speaking.
                enter_listening();
            }
            break;

        case conv::ConversationEventType::Error: {
            // Transport errors (disconnect / handshake) are fatal — the
            // session is gone and must be rebuilt. Server-side errors (bad
            // request, a no-op cancellation, rate-limit notices, …) leave the
            // session alive, so just log them and carry on.
            const bool transport_error = ev.error == conv::ConversationError::NotConnected ||
                                         ev.error == conv::ConversationError::TransportInit;
            if (transport_error) {
                ESP_LOGE(kTag, "transport error: %s — reconnecting", ev.text.c_str());
                state_.set_balloon_text("接続エラー", /*hold_ms=*/3000);
                recover_after_error();
            } else {
                ESP_LOGW(kTag, "server error (non-fatal): %s", ev.text.c_str());
            }
            break;
        }
        }
    }

    // ---- tool dispatch -----------------------------------------------------

    void dispatch_tool(const conv::ToolCall& call)
    {
        ESP_LOGI(kTag, "tool call: %s args=%s", call.name.c_str(), call.arguments_json.c_str());
        // Overlay feedback: tool handlers can take a moment (NVS, sensors).
        const ConvStatus prev_status = state_.conv.status.load(std::memory_order_relaxed);
        state_.conv.status.store(ConvStatus::ToolRunning, std::memory_order_relaxed);
        std::string result = R"({"ok":false,"error":"unknown tool"})";

        if (call.name == "ask_agent") {
            result = delegate_.start(call.arguments_json);
            if (provider_ == config::Provider::Gemini && result.find("\"ok\":true") != std::string::npos) {
                // Gemini: the function is declared NON_BLOCKING, so hold the
                // functionResponse until the agent's answer is in and send
                // it then with scheduling=INTERRUPT (the model voices it).
                // Injecting the answer as a text turn instead makes the
                // native-audio model close the socket with 1011.
                agent_call_id_ = call.call_id;
                ESP_LOGI(kTag, "ask_agent accepted; functionResponse deferred (id=%s)", call.call_id.c_str());
                if (state_.conv.status.load(std::memory_order_relaxed) == ConvStatus::ToolRunning) {
                    state_.conv.status.store(prev_status, std::memory_order_relaxed);
                }
                return;
            }
        } else if (auto r = agent_tools::dispatch(call.name, call.arguments_json, state_); r) {
            result = std::move(*r);
        } else if (call.name == "set_expression") {
            result = handle_set_expression(call.arguments_json);
        } else if (call.name == "set_head_pose") {
            result = handle_set_head_pose(call.arguments_json);
        } else if (call.name == "speak_katakoto") {
            result = handle_speak_katakoto(call.arguments_json);
        }

        // The model will issue a follow-up response after we return the tool
        // result; mark it pending so ResponseDone for the tool-call response
        // doesn't drop us back to Listening prematurely.
        tool_pending_ = true;
        auto r = client_->submit_tool_result(call.call_id, result);
        if (!r) {
            ESP_LOGE(kTag, "submit_tool_result failed: %d", static_cast<int>(r.error()));
        } else {
            ESP_LOGI(kTag, "tool result sent (id=%s, local=%d): %.*s", call.call_id.c_str(),
                     static_cast<int>(local_), 120, result.c_str());
        }
        // Back to whatever the turn was doing unless the handler moved us on
        // (speak_katakoto / a state change may already have set Talking).
        if (state_.conv.status.load(std::memory_order_relaxed) == ConvStatus::ToolRunning) {
            state_.conv.status.store(prev_status == ConvStatus::ToolRunning ? ConvStatus::Thinking : prev_status,
                                     std::memory_order_relaxed);
        }
        // ask_agent: once the model's acknowledgement is spoken we return to
        // Listening via set_local, which shows エージェント待ち while busy().
    }

    std::string handle_set_expression(const std::string& args)
    {
        cJSON* root = cJSON_Parse(args.c_str());
        if (root == nullptr) {
            return R"({"ok":false,"error":"bad arguments"})";
        }
        const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "expression");
        const char* name = cJSON_IsString(item) ? item->valuestring : nullptr;
        const auto expr = parse_expression(name);
        std::string result;
        if (expr) {
            state_.face.expression.store(static_cast<int>(*expr), std::memory_order_relaxed);
            result = R"({"ok":true})";
        } else {
            result = R"({"ok":false,"error":"unknown expression"})";
        }
        cJSON_Delete(root);
        return result;
    }

    // Synthesise the kana phrase through jtts and play it through the speaker.
    // Blocks the conversation task until playback drains, so the tool result
    // is sent back only after the audible utterance finishes — this avoids
    // overlapping with any follow-up reply the model might produce. The PCM
    // is generated into a PSRAM vector then streamed through seg_buf_ (the
    // same internal-RAM ring used by reply playback) to dodge PSRAM contention.
    std::string handle_speak_katakoto(const std::string& args)
    {
        cJSON* root = cJSON_Parse(args.c_str());
        if (root == nullptr) {
            return R"({"ok":false,"error":"bad arguments"})";
        }
        const cJSON* item = cJSON_GetObjectItemCaseSensitive(root, "kana");
        std::string kana_utf8;
        if (cJSON_IsString(item) && item->valuestring != nullptr) {
            kana_utf8 = item->valuestring;
        }
        cJSON_Delete(root);
        if (kana_utf8.empty()) {
            return R"({"ok":false,"error":"kana required"})";
        }

        const std::u32string kana = decode_utf8(kana_utf8);
        if (kana.empty()) {
            return R"({"ok":false,"error":"invalid utf8"})";
        }

        // Robotic-katakoto preset: low monotone male voice, slightly halting
        // mora pace. Deliberately different from the assistant's normal voice
        // so the user clearly hears it as a separate "mode".
        // Always the formant engine here: it *is* the robot voice, and it
        // synthesises in well under real time. Auto picked sanoTTS when its
        // weights were present (RTF ≈ 1.5), so a three-phrase katakoto line
        // spent ~3.3 s synthesising before the first sound — the whole tool
        // call took 6+ s and the conversation stalled meanwhile.
        std::uint32_t rate = 16000;
        stackchan::jtts::Options opt;
        opt.engine = stackchan::jtts::Engine::Formant;
        opt.voice = stackchan::jtts::Voice::Male;
        opt.f0_hz = 140.0f;
        opt.mora_ms = 140.0f;
        opt.gain = 0.8f;
        opt.sample_rate_hz = rate;

        std::vector<std::int16_t> pcm;
        auto r = stackchan::jtts::synthesize_ex(kana, pcm, opt);
        if (!r) {
            ESP_LOGW(kTag, "jtts synthesize failed: %s",
                     stackchan::jtts::to_string(r.error()));
            return R"({"ok":false,"error":"synthesize failed"})";
        }
        rate = *r;
        if (pcm.empty()) {
            return R"({"ok":true,"warning":"empty audio"})";
        }

        // I2S handoff: mic → speaker. We may be in Listening (mic primed) or
        // Thinking (mic primed but not being drained); either way the bus
        // needs to belong to the speaker before playRaw.
        M5.Mic.end();
        vTaskDelay(kI2sSettle);

        // Pre-compute peak envelope so the avatar mouth opens in sync with the
        // utterance even though we're not running the normal service_playback.
        const std::size_t env_window = rate * kEnvelopeStepMs / 1000u;
        std::vector<float> envelope;
        if (env_window > 0) {
            envelope.reserve((pcm.size() + env_window - 1) / env_window);
            for (std::size_t i = 0; i < pcm.size(); i += env_window) {
                std::int32_t peak = 0;
                const std::size_t end = std::min(i + env_window, pcm.size());
                for (std::size_t j = i; j < end; ++j) {
                    peak = std::max(peak, std::abs(static_cast<std::int32_t>(pcm[j])));
                }
                envelope.push_back(static_cast<float>(peak) / 32767.0f);
            }
        }

        auto update_mouth_from_envelope = [&](std::uint32_t elapsed_ms) {
            const std::size_t idx = elapsed_ms / kEnvelopeStepMs;
            const float open = idx < envelope.size() ? envelope[idx] : 0.0f;
            state_.face.mouth_open.store(open, std::memory_order_relaxed);
        };

        const std::uint32_t start_ms = now_ms();
        std::size_t pos = 0;
        std::size_t next = 0;
        while (pos < pcm.size()) {
            if (M5.Speaker.isPlaying(kSpeakerChannel) < kSegmentBuffers - 1) {
                const std::size_t n = std::min(kSegmentSamples, pcm.size() - pos);
                std::memcpy(seg_buf_[next], pcm.data() + pos, n * sizeof(std::int16_t));
                M5.Speaker.playRaw(seg_buf_[next], n, rate, /*stereo=*/false,
                                   /*repeat=*/1, kSpeakerChannel, /*stop_current_sound=*/false);
                pos += n;
                next = (next + 1) % kSegmentBuffers;
            }
            update_mouth_from_envelope(now_ms() - start_ms);
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        while (M5.Speaker.isPlaying(kSpeakerChannel) > 0) {
            update_mouth_from_envelope(now_ms() - start_ms);
            vTaskDelay(pdMS_TO_TICKS(10));
        }

        M5.Speaker.end();
        vTaskDelay(kI2sSettle);
        state_.face.mouth_open.store(0.0f, std::memory_order_relaxed);
        return R"({"ok":true})";
    }

    std::string handle_set_head_pose(const std::string& args)
    {
        cJSON* root = cJSON_Parse(args.c_str());
        if (root == nullptr) {
            return R"({"ok":false,"error":"bad arguments"})";
        }
        const cJSON* yaw = cJSON_GetObjectItemCaseSensitive(root, "yaw_deg");
        const cJSON* pitch = cJSON_GetObjectItemCaseSensitive(root, "pitch_deg");
        std::string result;
        if (cJSON_IsNumber(yaw) && cJSON_IsNumber(pitch)) {
            const float yaw_deg = std::clamp(static_cast<float>(yaw->valuedouble), -40.0f, 40.0f);
            const float pitch_deg = std::clamp(static_cast<float>(pitch->valuedouble), -10.0f, 25.0f);
            state_.servo.target_yaw_deg.store(yaw_deg, std::memory_order_relaxed);
            state_.servo.target_pitch_deg.store(pitch_deg, std::memory_order_relaxed);
            result = R"({"ok":true})";
        } else {
            result = R"({"ok":false,"error":"yaw_deg and pitch_deg required"})";
        }
        cJSON_Delete(root);
        return result;
    }

    // ---- members -----------------------------------------------------------

    const char* provider_name() const
    {
        switch (provider_) {
        case config::Provider::Gemini: return "Gemini";
        case config::Provider::XiaoZhi: return "XiaoZhi";
        default: return "OpenAI";
        }
    }

    SharedState& state_;
    std::string api_key_;
    config::Provider provider_;
    board::Si12tTouch* touch_; // top touch sensor for barge-in (may be null)
    std::string xiaozhi_url_;
    std::string xiaozhi_token_;
    std::string system_prompt_;
    std::string extra_headers_;
    agent_delegate::Delegate delegate_;
    conv::ConversationConfig config_{};
    std::unique_ptr<conv::ConversationService> client_;
    QueueHandle_t event_queue_{nullptr};

    // Per-provider audio rates set in the constructor.
    std::uint32_t mic_sample_rate_{8000};
    std::uint32_t speaker_sample_rate_{8000};
    std::size_t mic_chunk_samples_{320};
    std::size_t jitter_buffer_samples_{2400};

    Local local_{Local::Init};
    std::uint32_t thinking_since_ms_{0};
    bool tool_pending_{false};

    std::array<std::vector<std::int16_t>, 2> mic_buf_{};
    int mic_read_{0};

    std::vector<std::int16_t> assistant_pcm_;          // reply audio, in PSRAM (grows while streaming)
    bool audio_complete_{false};                       // every AssistantAudioChunk has arrived
    std::array<std::int16_t*, kSegmentBuffers> seg_buf_{}; // internal-RAM playback ring
    std::size_t seg_pos_{0};                           // next sample in assistant_pcm_ to play
    std::size_t dropped_samples_{0};                   // played samples already removed from assistant_pcm_
    std::size_t seg_next_{0};                          // next ring slot to write
    std::uint32_t last_progress_ms_{0}; // last chunk received or segment queued while speaking
    std::int64_t playback_start_us_{0};
    std::string assistant_text_;

    // Consecutive transport-failure count for exponential reconnect backoff.
    // Bumped on every recover_after_error(/*from_failure=*/true) and reset
    // when StateChanged → Listening fires for the new session (= the server
    // accepted setup). Capped backoff at kRecoverBackoffCapMs so prolonged
    // outages don't drag the wait time past 1 min — Gemini's preview-endpoint
    // 1011 storms typically last 10-30 s, so 60 s of grace is plenty.
    unsigned consecutive_recover_failures_{0};

    // --- audio-pipeline diagnostics ----------------------------------------
    // A chunk's identity is "the last sample offset in assistant_pcm_ at the
    // time it was appended". When seg_pos_ advances past that offset, the
    // chunk has been handed to M5.Speaker.playRaw — we measure recv→queued
    // latency for each chunk this way and pop the entry off pending_.
    struct PendingChunk {
        std::size_t end_sample_offset; // assistant_pcm_.size() after append
        std::int64_t recv_us;          // now_us() when we got the AssistantAudioChunk event
    };
    std::deque<PendingChunk> pending_chunks_;
    // Recv lag (event-queue hop): receiver's now - producer's emit_us. Mostly
    // measures FreeRTOS-queue + WS-task scheduling latency.
    conv::Stats<float> recv_lag_us_;
    // End-to-end queueing: now - recv_us at the moment seg_pos_ advances past
    // this chunk's end_sample_offset. Captures how long a chunk sat in
    // assistant_pcm_ before the playback loop grabbed it.
    conv::Stats<float> recv_to_queued_ms_;
    // Speaker queue depth (0..2) sampled each service_playback iteration.
    // 0 = under-run risk, 2 = healthy steady state.
    conv::Stats<float> spk_queue_;
    // Samples already received but not yet handed to playRaw at each
    // service_playback iteration. A growing lag means playback can't keep up
    // with the arrival rate; a near-zero lag means the speaker is the
    // bottleneck (or we're caught up).
    conv::Stats<float> pcm_lag_samples_;
};

void conversation_task_entry(void* arg)
{
    auto& args = *static_cast<ConversationTaskArgs*>(arg);
    auto* coordinator = new Coordinator(*args.state, args.api_key, args.provider, args.touch,
                                        args.xiaozhi_url, args.xiaozhi_token, args.system_prompt,
                                        args.extra_headers, args.agent_url, args.agent_token, args.seg_buf);
    coordinator->run();
    // run() only returns by deleting the task; keep the object alive regardless.
    vTaskDelete(nullptr);
}

} // namespace

void start_conversation_task(ConversationTaskArgs& args)
{
    xTaskCreatePinnedToCore(conversation_task_entry, "conversation", 8192, &args, 5, nullptr, 0);
}

} // namespace stackchan::app

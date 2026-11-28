// vanilla-watch: a watch-only window for the Wii U GamePad stream.
//
// Run vanilla-pipe with '-mirror' (in UDP mode). While a client (e.g. a PS
// Vita) is connected and playing, the pipe also sends the console's video
// and audio to this machine, and this program shows them. It never sends
// input, so it can't interfere with the client. The only thing it sends is
// a request for a full frame (IDR) when it needs one to start the picture.
//
// Keys: F11 or F = full screen, M = mute, Escape/Q = quit

#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <SDL.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vanilla.h>

#include "../pipe/def.h"

// The audio queue is kept short so sound stays in sync with the picture
#define MAX_QUEUED_AUDIO_MS 80

static volatile sig_atomic_t quit_requested = 0;

static void on_signal(int sig)
{
    (void) sig;
    quit_requested = 1;
}

static void usage(const char *argv0)
{
    printf("Usage: %s [--fullscreen] [--mute] [--offset N]\n", argv0);
    printf("\n");
    printf("Shows the Wii U GamePad stream that vanilla-pipe mirrors to this computer.\n");
    printf("Start the pipe with '-mirror', e.g.: sudo ./vanilla-pipe -udp -mirror wlan0\n");
    printf("\n");
    printf("  --fullscreen  start in full screen (toggle with F11 or F)\n");
    printf("  --mute        no sound (toggle with M)\n");
    printf("  --offset N    port offset the pipe mirrors to (default %d)\n", VANILLA_PIPE_MIRROR_PORT_OFFSET);
}

static void present(SDL_Renderer *renderer, SDL_Texture *texture, int tex_w, int tex_h)
{
    int out_w, out_h;
    SDL_GetRendererOutputSize(renderer, &out_w, &out_h);

    SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
    SDL_RenderClear(renderer);

    if (texture && tex_w > 0 && tex_h > 0) {
        // Keep the aspect ratio
        SDL_Rect dst;
        if ((long long) out_w * tex_h > (long long) out_h * tex_w) {
            dst.h = out_h;
            dst.w = (int) ((long long) out_h * tex_w / tex_h);
        } else {
            dst.w = out_w;
            dst.h = (int) ((long long) out_w * tex_h / tex_w);
        }
        dst.x = (out_w - dst.w) / 2;
        dst.y = (out_h - dst.h) / 2;
        SDL_RenderCopy(renderer, texture, NULL, &dst);
    }

    SDL_RenderPresent(renderer);
}

int main(int argc, char **argv)
{
    int fullscreen = 0;
    int muted = 0;
    int offset = VANILLA_PIPE_MIRROR_PORT_OFFSET;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--fullscreen")) {
            fullscreen = 1;
        } else if (!strcmp(argv[i], "--mute")) {
            muted = 1;
        } else if (!strcmp(argv[i], "--offset") && i + 1 < argc) {
            offset = atoi(argv[++i]);
        } else {
            usage(argv[0]);
            return strcmp(argv[i], "--help") && strcmp(argv[i], "-h") ? 1 : 0;
        }
    }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_EVENTS) < 0) {
        fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return 1;
    }

    SDL_Window *window = SDL_CreateWindow("Vanilla - Watching", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                          854, 480, SDL_WINDOW_RESIZABLE | (fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0));
    if (!window) {
        fprintf(stderr, "Couldn't create window: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Renderer *renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!renderer) {
        renderer = SDL_CreateRenderer(window, -1, 0);
    }
    if (!renderer) {
        fprintf(stderr, "Couldn't create renderer: %s\n", SDL_GetError());
        return 1;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");

    // Audio: 48 kHz stereo 16-bit, as the GamePad gets it
    SDL_AudioSpec want = {0}, have;
    want.freq = 48000;
    want.format = AUDIO_S16LSB;
    want.channels = 2;
    want.samples = 512;
    SDL_AudioDeviceID audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (!audio) {
        fprintf(stderr, "No audio: %s\n", SDL_GetError());
    } else {
        SDL_PauseAudioDevice(audio, 0);
    }
    const Uint32 max_queued_audio = 48000 * 4 * MAX_QUEUED_AUDIO_MS / 1000;

    // H.264 decoder, set up for low latency
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    AVCodecContext *dec = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!dec) {
        fprintf(stderr, "No H.264 decoder available\n");
        return 1;
    }
    dec->flags |= AV_CODEC_FLAG_LOW_DELAY;
    dec->flags2 |= AV_CODEC_FLAG2_FAST;
    dec->thread_count = 1; // frame threading would add a frame of delay per thread
    if (avcodec_open2(dec, codec, NULL) < 0) {
        fprintf(stderr, "Couldn't open the H.264 decoder\n");
        return 1;
    }
    AVPacket *pkt = av_packet_alloc();
    AVFrame *frame = av_frame_alloc();

    if (vanilla_start_watch((uint16_t) offset) != VANILLA_SUCCESS) {
        fprintf(stderr, "Couldn't start watching (is another Vanilla instance using the ports?)\n");
        return 1;
    }

    printf("Waiting for video from vanilla-pipe on ports %d/%d (start the pipe with '-mirror')...\n",
           50120 + offset, 50121 + offset);

    SDL_Texture *texture = NULL;
    int tex_w = 0, tex_h = 0;
    int have_picture = 0;
    Uint32 last_video = 0;
    int waiting_message_shown = 0;

    while (!quit_requested) {
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                quit_requested = 1;
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode k = ev.key.keysym.sym;
                if (k == SDLK_ESCAPE || k == SDLK_q) {
                    quit_requested = 1;
                } else if (k == SDLK_F11 || k == SDLK_f) {
                    fullscreen = !fullscreen;
                    SDL_SetWindowFullscreen(window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
                } else if (k == SDLK_m) {
                    muted = !muted;
                    if (audio && muted) SDL_ClearQueuedAudio(audio);
                }
            }
        }

        int new_picture = 0;
        vanilla_event_t event;
        while (vanilla_poll_event(&event)) {
            if (event.type == VANILLA_EVENT_VIDEO) {
                last_video = SDL_GetTicks();
                pkt->data = (uint8_t *) event.data;
                pkt->size = (int) event.size;
                if (avcodec_send_packet(dec, pkt) >= 0) {
                    while (avcodec_receive_frame(dec, frame) >= 0) {
                        if (!texture || frame->width != tex_w || frame->height != tex_h) {
                            if (texture) SDL_DestroyTexture(texture);
                            tex_w = frame->width;
                            tex_h = frame->height;
                            texture = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_IYUV, SDL_TEXTUREACCESS_STREAMING, tex_w, tex_h);
                        }
                        if (texture && frame->format == AV_PIX_FMT_YUV420P) {
                            SDL_UpdateYUVTexture(texture, NULL,
                                                 frame->data[0], frame->linesize[0],
                                                 frame->data[1], frame->linesize[1],
                                                 frame->data[2], frame->linesize[2]);
                            new_picture = 1;
                            have_picture = 1;
                        }
                        av_frame_unref(frame);
                    }
                }
            } else if (event.type == VANILLA_EVENT_AUDIO) {
                if (audio && !muted) {
                    // Drop old audio rather than drift behind the picture
                    if (SDL_GetQueuedAudioSize(audio) > max_queued_audio) {
                        SDL_ClearQueuedAudio(audio);
                    }
                    SDL_QueueAudio(audio, event.data, (Uint32) event.size);
                }
            }
            vanilla_free_event(&event);
        }

        if (new_picture || !have_picture) {
            present(renderer, have_picture ? texture : NULL, tex_w, tex_h);
        } else {
            SDL_Delay(1);
        }

        // Let the user know if nothing is coming in
        Uint32 now = SDL_GetTicks();
        if (now - last_video > 3000) {
            if (!waiting_message_shown) {
                printf("No video from the pipe right now (is a client connected, and the pipe started with '-mirror'?)\n");
                waiting_message_shown = 1;
            }
        } else {
            waiting_message_shown = 0;
        }
    }

    vanilla_stop();

    if (texture) SDL_DestroyTexture(texture);
    av_frame_free(&frame);
    av_packet_free(&pkt);
    avcodec_free_context(&dec);
    if (audio) SDL_CloseAudioDevice(audio);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

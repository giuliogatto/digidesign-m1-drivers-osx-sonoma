#import "MboxLog.h"
#import "MboxProtocol.h"
#import "MboxRing.h"
#import "MboxUSB.h"

#import <math.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>
#import <unistd.h>

static void usage(void) {
    fprintf(stderr,
            "Uso:\n"
            "  mboxctl info\n"
            "  mboxctl play [--rate 44100|48000] [--seconds 3] [--freq 440]\n"
            "  mboxctl meter [--rate 44100|48000] [--seconds 5]\n"
            "  mboxctl source analog|spdif\n"
            "  mboxctl clock internal|spdif\n");
}

static int scan_or_explain(void) {
    uint16_t product = 0;
    int found = MboxEngineScan(&product);
    if (found == 1) {
        return 0;
    }
    if (found < 0) {
        fprintf(stderr, "Trovata una Digidesign USB %04x. Questo driver è per la Mbox 1 originale (0dba:1000).\n", product);
        return 1;
    }
    fprintf(stderr, "Nessuna Digidesign Mbox 1 trovata. Collega l'interfaccia a una porta USB e riprova.\n");
    return 1;
}

static uint32_t argument_u32(int argc, char **argv, const char *name, uint32_t fallback) {
    for (int i = 0; i < argc - 1; i++) {
        if (strcmp(argv[i], name) == 0) {
            return (uint32_t)strtoul(argv[i + 1], NULL, 10);
        }
    }
    return fallback;
}

static const char *argument_string(int argc, char **argv, int index) {
    return index < argc ? argv[index] : NULL;
}

static int open_engine(MboxEngineRef *engine, uint32_t rate, bool inputSPDIF, bool clockSPDIF) {
    if (scan_or_explain() != 0) {
        return 1;
    }
    MboxConfig config = {.sampleRate = rate, .inputSPDIF = inputSPDIF, .clockSPDIF = clockSPDIF};
    char error[256] = {0};
    MboxEngineRef created = MboxEngineCreate();
    if (!MboxEngineOpen(created, &config, error, sizeof error)) {
        fprintf(stderr, "Apertura fallita: %s\n", error[0] ? error : "errore USB");
        fprintf(stderr, "Dettagli anche in /tmp/mbox1.log\n");
        MboxEngineDestroy(created);
        return 1;
    }
    *engine = created;
    return 0;
}

static int command_info(void) {
    MboxEngineRef engine = NULL;
    if (open_engine(&engine, kMboxRate48000, false, false) != 0) {
        return 1;
    }
    MboxInfo info;
    memset(&info, 0, sizeof info);
    MboxEngineCopyInfo(engine, &info);
    printf("Prodotto: %s\n", info.product[0] ? info.product : "Mbox");
    printf("Firmware: %s (bcdDevice 0x%04x)\n", info.firmware[0] ? info.firmware : "sconosciuto", info.bcdDevice);
    printf("Ingresso: %s\n", info.inputSPDIF ? "S/PDIF" : "analogico");
    printf("Clock: %s", info.clockSPDIF ? "S/PDIF" : "interno");
    if (!info.clockSPDIF) {
        printf(", %u Hz", info.clockRate);
    }
    printf("\n");
    if (info.bcdDevice != 0 && !info.firmwareOK) {
        printf("Questa firmware è precedente alla 0.22. Su Linux è nota per rumore bianco a scatti;\n");
        printf("l'aggiornamento è quello pubblicato da Avid e va applicato da un Mac con i driver originali.\n");
    } else if (info.firmwareOK) {
        printf("Firmware nella versione che il driver Linux considera stabile.\n");
    }
    MboxEngineDestroy(engine);
    return 0;
}

static int command_route(int argc, char **argv, int clock) {
    const char *value = argument_string(argc, argv, 2);
    if (value == NULL) {
        usage();
        return 1;
    }
    int spdif = 0;
    if (strcmp(value, "spdif") == 0) {
        spdif = 1;
    } else if (strcmp(value, "analog") == 0 || strcmp(value, "internal") == 0) {
        spdif = 0;
    } else {
        usage();
        return 1;
    }
    MboxEngineRef engine = NULL;
    if (open_engine(&engine, kMboxRate48000, clock ? false : spdif, clock ? spdif : false) != 0) {
        return 1;
    }
    char error[256] = {0};
    bool inputSPDIF = !clock && spdif;
    bool clockSPDIF = clock && spdif;
    if (!MboxEngineSetRouting(engine, inputSPDIF, clockSPDIF, error, sizeof error)) {
        fprintf(stderr, "Comando rifiutato: %s\n", error[0] ? error : "errore");
        MboxEngineDestroy(engine);
        return 1;
    }
    printf("%s impostato su %s.\n", clock ? "Clock" : "Ingresso", spdif ? "S/PDIF" : (clock ? "interno" : "analogico"));
    MboxEngineDestroy(engine);
    return 0;
}

static int command_stream(int argc, char **argv, int play) {
    uint32_t rate = argument_u32(argc, argv, "--rate", kMboxRate48000);
    uint32_t seconds = argument_u32(argc, argv, "--seconds", play ? 3u : 5u);
    uint32_t frequency = argument_u32(argc, argv, "--freq", 440u);
    if (!MboxRateIsValid(rate) || seconds == 0 || seconds > 30) {
        usage();
        return 1;
    }
    if (play) {
        fprintf(stderr, "Abbassa la manopola di uscita della Mbox. Tra un secondo parte una sinusoide a %u Hz.\n", frequency);
        sleep(1);
    }
    MboxEngineRef engine = NULL;
    if (open_engine(&engine, rate, false, false) != 0) {
        return 1;
    }
    MboxRing *playback = mbox_ring_create(kMboxRingFrames);
    MboxRing *capture = mbox_ring_create(kMboxRingFrames);
    mbox_ring_prefill_silence(playback, kMboxTargetFill);
    char error[256] = {0};
    if (!MboxEngineStart(engine, playback, capture, error, sizeof error)) {
        fprintf(stderr, "Stream non partito: %s\n", error[0] ? error : "errore");
        mbox_ring_destroy(playback);
        mbox_ring_destroy(capture);
        MboxEngineDestroy(engine);
        return 1;
    }

    double phase = 0;
    double step = 2.0 * M_PI * (double)frequency / (double)rate;
    uint32_t total = rate * seconds;
    uint32_t sent = 0;
    float peak = 0;
    while (sent < total) {
        if (play && mbox_ring_fill(playback) < kMboxRingFrames / 2u) {
            float block[256 * 2];
            uint32_t count = 256;
            if (sent + count > total) {
                count = total - sent;
            }
            for (uint32_t i = 0; i < count; i++) {
                float sample = 0.25f * sinf((float)phase);
                phase += step;
                if (phase > 2.0 * M_PI) {
                    phase -= 2.0 * M_PI;
                }
                block[i * 2u] = sample;
                block[i * 2u + 1u] = sample;
            }
            mbox_ring_write(playback, block, count);
            sent += count;
        } else if (!play) {
            float block[1024 * 2];
            uint32_t count = mbox_ring_read(capture, block, 1024);
            for (uint32_t i = 0; i < count; i++) {
                float left = fabsf(block[i * 2u]);
                float right = fabsf(block[i * 2u + 1u]);
                if (left > peak) {
                    peak = left;
                }
                if (right > peak) {
                    peak = right;
                }
            }
            float db = peak > 0.00001f ? 20.f * log10f(peak) : -100.f;
            printf("\rpicco ingresso %6.1f dBFS   ", db);
            fflush(stdout);
            sent += rate / 20u;
            usleep(50 * 1000);
        } else {
            usleep(2000);
        }
    }
    if (!play) {
        printf("\n");
    }
    MboxEngineStop(engine);
    MboxEngineDestroy(engine);
    mbox_ring_destroy(playback);
    mbox_ring_destroy(capture);
    printf("%s terminato.\n", play ? "Playback" : "Meter");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 2) {
            usage();
            return 1;
        }
        if (strcmp(argv[1], "info") == 0) {
            return command_info();
        }
        if (strcmp(argv[1], "source") == 0) {
            return command_route(argc, argv, 0);
        }
        if (strcmp(argv[1], "clock") == 0) {
            return command_route(argc, argv, 1);
        }
        if (strcmp(argv[1], "play") == 0) {
            return command_stream(argc, argv, 1);
        }
        if (strcmp(argv[1], "meter") == 0) {
            return command_stream(argc, argv, 0);
        }
        usage();
        return 1;
    }
}

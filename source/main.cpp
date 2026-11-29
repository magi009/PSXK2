// PSX-K2 — Emulador de PlayStation para Switch 2 con kaiHEN (libounce + OunceVK), formato .nro
#include "audio.h"
#include "config.h"
#include "core_host.h"
#include "covers.h"
#include "net.h"
#include "input.h"
#include "log.h"
#include "menu.h"
#include "paths.h"
#include "perf.h"
#include "romarchive.h"
extern "C" bool psxk2JitInit();
extern "C" unsigned long psxk2_mdec_words;   // parche en mdec.c: palabras decodificadas por el MDEC
#include "video.h"
#include <switch.h>
#include <cstring>
#include <string>

int main(int argc, char** argv) {
    appletSetFocusHandlingMode(AppletFocusHandlingMode_SuspendHomeSleep);
    paths::init();
    logx::init((paths::logs + "/psx-k2.log").c_str());
    LOGI("PSX-K2 iniciando");

    // Reparto de núcleos de CPU: los hilos que crea el núcleo (GPU, texturas, portadas) nacen con
    // menor prioridad y prefieren el núcleo por defecto del proceso. Si el hilo principal (emulación,
    // siempre ocupado) se queda ahí, el hilo de GPU no consigue CPU y todo va a pocos fps.
    // Por eso el hilo principal se mueve a otro núcleo y deja libre el de por defecto.
    {
        u64 mask = 0;
        svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0);
        int cur = svcGetCurrentProcessorNumber();
        int target = -1;
        for (int c = 1; c < 8 && target < 0; c++) if ((mask & (1ULL << c)) && c != cur) target = c;
        if (target >= 0 && R_SUCCEEDED(svcSetThreadCoreMask(CUR_THREAD_HANDLE, target, (u32)(1u << target))))
            LOGI("[cpu] núcleos disponibles 0x%llx; hilo principal: núcleo %d -> %d", (unsigned long long)mask, cur, target);
        else
            LOGI("[cpu] núcleos disponibles 0x%llx; hilo principal se queda en el núcleo %d", (unsigned long long)mask, cur);
    }

    Config& cfg = Config::get();
    cfg.loadGlobal();

    Video video;
    if (!video.init()) { logx::shutdown(); return 1; }
    cfg.setActiveRenderer(video.isVulkan() ? "hardware_vk" : "software");
    psxk2JitInit();   // búfer JIT de kaiHEN para el dynarec (si falla, el núcleo usa el intérprete)
    LOGI("[video] renderizador activo: %s", cfg.activeRenderer());
    Audio audio; audio.init();
    Input input; input.init();
    CoreHost core(video, audio, input);
    core.init();
    Menu menu(video, input, core);
    menu.init();
    net::init();
    covers::init(video);

    AppletOperationMode lastMode = appletGetOperationMode();
    bool shotPending = false;
    u64 beatTick = armGetSystemTick(); unsigned beatFrames = 0;
    // Protección de rendimiento
    unsigned lastFpsSerial = 0, slowSeconds = 0; double lastGuardAction = -100;

    // Protección de rendimiento: cada bajada se comprueba y se deshace si no sirve
    struct { bool active = false, gpu = false; const char* id = ""; const char* label = ""; int oldIdx = 0;
             float fpsBefore = 0; double at = 0; bool gpuCertain = false; } trial;
    // fps de los últimos segundos (para comparar medias y no un segundo suelto)
    float fpsHist[16] = {}; unsigned fpsHistN = 0;
    auto fpsAvg = [&](unsigned secs) {
        unsigned n = secs < fpsHistN ? secs : fpsHistN; float a = 0;
        for (unsigned i = 0; i < n; i++) a += fpsHist[(fpsHistN - 1 - i) % 16];
        return n ? a / n : 0.f;
    };
    double lastFailT = -1000;   // tras una prueba fallida, un minuto sin probar más
    int cpuStep = 0;
    bool gpuTried = false;
    bool boostApplied = false;
    bool cpuBound = false, cpuWarned = false;
    double lastLoadT = 0;
    double lastVideoT = -1;   // último segundo con vídeo (MDEC) en marcha
    double paceAcc = 0.0;
    int bootSlot = -1, stateAfterLoad = -1, stateDelay = 0;   // "Load" desde la biblioteca
    while (appletMainLoop() && !menu.quit) {
        u64 tFrame = perf::now();
        input.update();
        if (input.quitRequested()) { LOGI("salida de emergencia (− + + 2 s)"); break; }

        // Carga/cierre de juego fuera de cualquier frame (Vulkan puede cambiar de dispositivo)
        if (menu.pendingUnload) { menu.pendingUnload = false; core.unloadGame(); }
        if (menu.pendingReset) { menu.pendingReset = false; core.reset(); }
        // Tras cargar con "Load": el estado se aplica a los pocos ciclos, con el renderizador ya listo
        auto loaded = [&](const std::string& rom) {
            menu.onGameLoaded(rom);
            if (bootSlot >= 0) { stateAfterLoad = bootSlot; stateDelay = 3; }
            bootSlot = -1;
        };
        if (!menu.pendingRom.empty()) {
            std::string rom = menu.pendingRom, err;
            menu.pendingRom.clear();
            bootSlot = menu.pendingStateSlot; menu.pendingStateSlot = -1;
            if (romarc::isVirtual(rom)) {
                // Juego comprimido: se descomprime en segundo plano y se carga al terminar
                if (romarc::state() != romarc::State::Running) romarc::startExtract(rom);
            } else if (core.loadGame(rom, err)) loaded(rom); else { menu.setError(err); bootSlot = -1; }
        }
        if (stateAfterLoad >= 0 && core.loaded() && --stateDelay <= 0) {
            int sl = stateAfterLoad; stateAfterLoad = -1;
            bool ok = core.loadState(sl);
            LOGI("[main] estado %d al arrancar: %s", sl, ok ? "cargado" : "error");
            menu.toast(ok ? "Estado " + std::to_string(sl) + " cargado" : "No se pudo cargar el estado " + std::to_string(sl));
            if (ok) menu.open = false;
        }
        if (romarc::state() == romarc::State::Done) {
            std::string rom = romarc::result(), err;
            romarc::reset();
            if (core.loadGame(rom, err)) loaded(rom); else { menu.setError(err); bootSlot = -1; }
        } else if (romarc::state() == romarc::State::Failed) {
            bootSlot = -1;
            menu.setError(romarc::error());
            romarc::reset();
        }

        // Cambio portátil <-> dock o de opciones del frontend
        AppletOperationMode mode = appletGetOperationMode();
        if (mode != lastMode || cfg.consumeFrontendDirty()) { lastMode = mode; video.applyOutputMode(); }
        video.updateRefresh(core.nominalFps());   // pantalla 120 Hz: aplica las tasas si cambian
        { u64 t = perf::now(); video.beginFrame(); perf::add(perf::Wait, t, perf::now()); }

        // El atajo del menú se procesa UNA vez por frame (antes se abría y cerraba en el mismo frame)
        if (input.hotkey() == Hotkey::Menu && core.loaded()) menu.open = !menu.open;
        else if (core.loaded() && !menu.open) {
            switch (input.hotkey()) {
            case Hotkey::SaveState: menu.toast(core.saveState(cfg.index("state_slot")) ? "Estado guardado" : "Error al guardar"); break;
            case Hotkey::LoadState: menu.toast(core.loadState(cfg.index("state_slot")) ? "Estado cargado" : "Ranura vacía"); break;
            case Hotkey::Screenshot: shotPending = true; break;
            case Hotkey::NextDisc:
                if (core.discCount() > 1) {
                    unsigned n = (core.discIndex() + 1) % core.discCount();
                    menu.toast(core.swapDisc(n) ? "Disco " + std::to_string(n + 1) : "No se pudo cambiar disco");
                }
                break;
            default: break;
            }
        }
        // Protección de rendimiento: si el juego no aguanta 57 fps durante 3 s seguidos, baja un nivel
        // la resolución interna de ESTE juego. Se ignoran los primeros 15 s (compilación de shaders).
        if (core.loaded() && !menu.open && !input.fastForward() && !menu.turbo && core.fpsSerial() != lastFpsSerial) {
            lastFpsSerial = core.fpsSerial();
            double t = core.secondsSinceLoad();
            fpsHist[fpsHistN++ % 16] = core.fps();
            // Vídeo (MDEC activo): mientras dura y unos segundos después, la protección no juzga nada.
            // Los vídeos cargan la GPU de otra forma que el juego y una prueba medida ahí no dice nada.
            {
                static unsigned long lastMdec = 0;
                unsigned long m = psxk2_mdec_words;
                if (m - lastMdec > 2000) lastVideoT = t;
                lastMdec = m;
            }
            bool inVideo = lastVideoT >= 0 && t - lastVideoT < 4;
            // Relativo a la velocidad del juego: un juego PAL va bien a 50 fps (antes se tomaba como lento)
            slowSeconds = (t > 15 && !inVideo && core.fps() < core.nominalFps() * 0.95) ? slowSeconds + 1 : 0;
            const char* guard = cfg.value("perf_guard");
            if (t < lastLoadT) { cpuBound = cpuWarned = gpuTried = false; trial.active = false; lastGuardAction = 0; cpuStep = 0; lastVideoT = -1; lastFailT = -1000; fpsHistN = 0; }
            lastLoadT = t;
            // Cada cambio de la protección es una prueba: a los 8 s, si no ganó al menos 2 fps, se deshace
            // (nunca se pierde calidad a cambio de nada).
            if (trial.active && lastVideoT >= trial.at - 4) {
                Scope prev = cfg.editScope;
                cfg.editScope = Scope::Game;
                cfg.setIndex(trial.id, trial.oldIdx);
                cfg.editScope = prev;
                LOGI("[perf] %s: hubo vídeo durante la prueba, se deshace sin sacar conclusiones", trial.id);
                trial.active = false;
                lastGuardAction = t; slowSeconds = 0;
            }
            // Se mide la media de los segundos 4 a 9 (los primeros llevan el tirón del cambio)
            if (trial.active && t - trial.at >= 9) {
                float gain = fpsAvg(5) - trial.fpsBefore;
                // Con la emulación muy holgada el límite es seguro la GPU: bajar MSAA o resolución no puede
                // ir peor, así que una cifra negativa es solo que la escena cambió
                float need = trial.gpuCertain ? 0.f : 2.f;
                Scope prev = cfg.editScope;
                cfg.editScope = Scope::Game;
                if (gain < need) {
                    cfg.setIndex(trial.id, trial.oldIdx);
                    lastFailT = t;
                    // Solo se culpa a la CPU si la emulación de verdad va justa
                    if (trial.gpu && perf::get().avg[perf::Emu] >= 800.f / (float)core.nominalFps()) cpuBound = true;
                    LOGI("[perf] %s no sirvió (%+.1f fps, emulación %.1f ms): se deshace", trial.id, gain,
                         perf::get().avg[perf::Emu]);
                } else {
                    // Tras aliviar la CPU el cuello puede pasar a la GPU: se vuelve a mirar con los datos nuevos
                    if (!trial.gpu) cpuBound = false;
                    LOGI("[perf] %s sirvió: %+.1f fps", trial.id, gain);
                    menu.toast(std::string(trial.label) + ": " + std::to_string((int)(gain + 0.5f)) + " fps más");
                }
                cfg.editScope = prev;
                trial.active = false;
                lastGuardAction = t; slowSeconds = 0;
            }
            if (slowSeconds >= 3 && !inVideo && strcmp(guard, "off") && t - lastGuardAction > 10 && t - lastFailT > 60 &&
                !trial.active) {
                lastGuardAction = t; slowSeconds = 0;
                int res = cfg.index("internal_res"), msaa = cfg.index("msaa");
                bool vk = !strcmp(cfg.activeRenderer(), "hardware_vk");
                float emu = perf::get().avg[perf::Emu];
                float budget = 1000.f / (float)core.nominalFps();   // 16,7 ms (NTSC) o 20 ms (PAL)
                // Si la emulación sola ya pasa del tiempo de un frame, es la CPU: no se toca la imagen
                if (emu >= budget * 0.95f) cpuBound = true;
                auto startTrial = [&](const char* id, int newIdx, const char* label, bool gpu) {
                    trial.active = true; trial.at = t; trial.fpsBefore = fpsAvg(3);
                    trial.gpuCertain = gpu && emu < budget * 0.6f;
                    trial.id = id; trial.oldIdx = cfg.index(id); trial.label = label; trial.gpu = gpu;
                    Scope prev = cfg.editScope;
                    cfg.editScope = Scope::Game;
                    cfg.setIndex(id, newIdx);
                    cfg.editScope = prev;
                    LOGI("[perf] %.1f fps (emulación %.1f ms de %.1f): prueba %s", core.fps(), emu, budget, label);
                    menu.toast(std::string("Rendimiento: probando ") + label);
                };
                bool acted = false;
                if (!strcmp(guard, "auto") && cpuBound) {
                    // Escalera de CPU: solo cosas que no cambian cómo se ve el juego
                    while (!acted && cpuStep < 2) {
                        int step = cpuStep++;
                        if (step == 0 && cfg.index("software_fb") == 0) {
                            startTrial("software_fb", 1, "framebuffer por software desactivado", false); acted = true;
                        } else if (step == 1 && cfg.index("pgxp_mode") == 2) {
                            startTrial("pgxp_mode", 1, "PGXP solo memoria", false); acted = true;
                        }
                    }
                } else if (!strcmp(guard, "auto") && ((vk && msaa > 0) || res > 0)) {
                    if (vk && msaa > 0) startTrial("msaa", msaa - 1, "MSAA más bajo", true);
                    else startTrial("internal_res", res - 1, "resolución interna más baja", true);
                    acted = true;
                }
                if (!acted && cpuBound && !strcmp(guard, "auto") && cpuStep >= 2 && !gpuTried && vk && msaa > 1) {
                    gpuTried = true;   // una sola prueba: si no sirve, se deshace y queda claro que es la CPU
                    startTrial("msaa", msaa - 1, "MSAA más bajo", true);
                    acted = true;
                }
                if (!acted && !cpuWarned && cpuBound) {
                    LOGI("[perf] %.1f fps limitado por CPU (emulación %.1f ms de %.1f), sin más ajustes que probar",
                         core.fps(), emu, budget);
                    if (!strcmp(cfg.coreValue("beetle_psx_hw_cpu_dynarec"), "disabled"))
                        menu.toast("Este juego pide más CPU de la que hay en esta zona (" + std::to_string((int)emu) + " ms): prueba CPU y rendimiento > Dynarec (JIT)");
                    else
                        menu.toast("Este juego pide más CPU de la que hay en esta zona (" + std::to_string((int)emu) + " ms)");
                    cpuWarned = true;
                }
            }
        }

        if (menu.screenshotRequested) { shotPending = true; menu.screenshotRequested = false; }

        {   // Modo boost: se aplica en vivo (antes solo al cargar el juego)
            bool want = core.loaded() && cfg.isOn("cpu_boost");
            if (want != boostApplied) {
                appletSetCpuBoostMode(want ? ApmCpuBoostMode_FastLoad : ApmCpuBoostMode_Normal);
                boostApplied = want;
                LOGI("[perf] modo boost %s", want ? "activado" : "desactivado");
            }
        }
        bool fastFwd = input.fastForward() || menu.turbo;
        video.setLive(core.loaded() && !menu.open && !fastFwd);
        // Juego PAL (50 fps) con la pantalla a 60 Hz: se emula 5 de cada 6 vueltas (si no, iba un 20 % rápido)
        bool runNow = true;
        if (core.loaded() && !menu.open && !fastFwd) {
            double ratio = core.nominalFps() / video.loopHz();
            if (ratio < 0.98) {
                paceAcc += ratio;
                if (paceAcc >= 1.0) paceAcc -= 1.0; else runNow = false;
            } else paceAcc = 0.0;
        }
        if (core.loaded() && !menu.open && !runNow) {
            video.redrawLast();
            menu.drawOsd();
        } else if (core.loaded() && !menu.open) {
            { u64 t = perf::now(); core.runFrame(fastFwd); perf::add(perf::Emu, t, perf::now()); }
            if (shotPending) {               // se captura antes de dibujar el OSD
                std::string p;
                menu.toast(core.takeScreenshot(p) ? "Captura guardada" : "Error en captura");
                shotPending = false;
            }
            { u64 t = perf::now(); menu.drawOsd(); perf::add(perf::Ui, t, perf::now()); }
        } else {
            u64 t = perf::now();
            if (core.loaded()) video.redrawLast(); else video.clearScreen();
            menu.draw();
            perf::add(perf::Ui, t, perf::now());
        }
        { u64 t = perf::now(); video.swap(); video.extraPresent(); perf::add(perf::Submit, t, perf::now()); }
        perf::add(perf::Frame, tFrame, perf::now());
        perf::endFrame();
        beatFrames++;
        if (armTicksToNs(armGetSystemTick() - beatTick) >= 5000000000ULL) {
            const perf::Stats& ps = perf::get();
            LOGI("[main] vivo: %u ciclos en 5 s, juego %s (%.1f fps), menú %s | ms: emu %.1f (pico %.1f) "
                 "interfaz %.1f espera %.1f envío %.1f frame %.1f (pico %.1f) GPU PSX-K2 %.1f | RAM %llu/%llu MB", beatFrames,
                 core.loaded() ? "sí" : "no", core.fps(), menu.open ? "abierto" : "cerrado",
                 ps.avg[perf::Emu], ps.peak[perf::Emu], ps.avg[perf::Ui], ps.avg[perf::Wait], ps.avg[perf::Submit],
                 ps.avg[perf::Frame], ps.peak[perf::Frame], video.gpuMs(), ps.memUsed >> 20, ps.memTotal >> 20);
            beatTick = armGetSystemTick(); beatFrames = 0;
        }
    }

    cfg.saveGlobal();
    // "Reiniciar ahora" (cambio de renderizador): el hbloader vuelve a abrir este mismo .nro al salir
    if (menu.restartRequested && envHasNextLoad()) {
        std::string self = (argc > 0 && argv[0] && argv[0][0]) ? argv[0] : paths::root + "/psx-k2.nro";
        std::string args = "\"" + self + "\"";
        Result rc = envSetNextLoad(self.c_str(), args.c_str());
        LOGI("[main] reinicio: %s (rc=0x%x)", self.c_str(), rc);
    }
    romarc::shutdown();
    covers::shutdown();
    core.deinit();
    menu.shutdown();
    net::shutdown();
    audio.shutdown();
    video.shutdown();
    LOGI("PSX-K2 cerrado");
    logx::shutdown();
    return 0;
}

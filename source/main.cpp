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
    struct { bool active = false; const char* id = ""; int oldIdx = 0; float fpsBefore = 0; double at = 0; } trial;
    bool cpuBound = false, cpuWarned = false;
    double lastLoadT = 0;
    double paceAcc = 0.0;                         // ritmo de juegos PAL en pantalla de 60 Hz
    while (appletMainLoop() && !menu.quit) {
        u64 tFrame = perf::now();
        input.update();
        if (input.quitRequested()) { LOGI("salida de emergencia (− + + 2 s)"); break; }

        // Carga/cierre de juego fuera de cualquier frame (Vulkan puede cambiar de dispositivo)
        if (menu.pendingUnload) { menu.pendingUnload = false; core.unloadGame(); }
        if (menu.pendingReset) { menu.pendingReset = false; core.reset(); }
        if (!menu.pendingRom.empty()) {
            std::string rom = menu.pendingRom, err;
            menu.pendingRom.clear();
            if (core.loadGame(rom, err)) menu.onGameLoaded(rom); else menu.setError(err);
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
            // Relativo a la velocidad del juego: un juego PAL va bien a 50 fps (antes se tomaba como lento)
            slowSeconds = (t > 15 && core.fps() < core.nominalFps() * 0.95) ? slowSeconds + 1 : 0;
            const char* guard = cfg.value("perf_guard");
            if (t < lastLoadT) { cpuBound = cpuWarned = false; trial.active = false; lastGuardAction = 0; }   // juego nuevo o reinicio
            lastLoadT = t;
            // Comprobación de cada bajada: si a los 8 s no ha subido al menos 2 fps, no era la GPU.
            // Se deshace (no se pierde calidad para nada) y no se baja nada más en esta partida.
            if (trial.active && t - trial.at >= 8) {
                float gain = core.fps() - trial.fpsBefore;
                Scope prev = cfg.editScope;
                cfg.editScope = Scope::Game;
                if (gain < 2.f) {
                    cfg.setIndex(trial.id, trial.oldIdx);
                    cpuBound = true;
                    LOGI("[perf] bajar %s no sirvió (%+.1f fps, emulación %.1f ms): se deshace, el límite es la CPU",
                         trial.id, gain, perf::get().avg[perf::Emu]);
                    menu.toast("Límite de CPU, no de GPU: se restauró la calidad. Prueba Framebuffer por software "
                               "desactivado o PGXP \"Solo memoria\"");
                } else {
                    LOGI("[perf] bajar %s sirvió: %+.1f fps", trial.id, gain);
                }
                cfg.editScope = prev;
                trial.active = false;
                lastGuardAction = t; slowSeconds = 0;
            }
            if (slowSeconds >= 3 && strcmp(guard, "off") && t - lastGuardAction > 10 && !trial.active) {
                lastGuardAction = t; slowSeconds = 0;
                int res = cfg.index("internal_res"), msaa = cfg.index("msaa");
                bool vk = !strcmp(cfg.activeRenderer(), "hardware_vk");
                // Primero se baja lo que cuesta GPU (el núcleo espera a la GPU dentro de su frame, así que el
                // tiempo de emulación también sube cuando la GPU va justa). Si ya no queda nada que bajar y la
                // emulación se come el frame, el cuello es la CPU.
                float emu = perf::get().avg[perf::Emu];
                float budget = 1000.f / (float)core.nominalFps();   // 16,7 ms (NTSC) o 20 ms (PAL)
                if (!cpuBound && !strcmp(guard, "auto") && ((vk && msaa > 0) || res > 0)) {
                    trial.active = true; trial.at = t; trial.fpsBefore = core.fps();
                    trial.id = (vk && msaa > 0) ? "msaa" : "internal_res";
                    trial.oldIdx = (vk && msaa > 0) ? msaa : res;
                    Scope prev = cfg.editScope;
                    cfg.editScope = Scope::Game;
                    if (vk && msaa > 0) {              // el MSAA es lo más caro: se baja primero
                        cfg.setIndex("msaa", msaa - 1);
                        LOGI("[perf] %.1f fps: MSAA %d -> %d", core.fps(), msaa, msaa - 1);
                        menu.toast(msaa - 1 ? "Rendimiento: MSAA bajado a " + std::to_string(1 << (msaa - 1)) + "x"
                                            : std::string("Rendimiento: MSAA desactivado"));
                    } else {
                        cfg.setIndex("internal_res", res - 1);
                        LOGI("[perf] %.1f fps: resolución interna %d -> %d", core.fps(), res, res - 1);
                        menu.toast("Rendimiento: resolución interna bajada a " + std::to_string(1 << (res - 1)) + "x");
                    }
                    cfg.editScope = prev;
                } else if (cpuBound || emu > budget * 0.8f) {
                    LOGI("[perf] %.1f fps limitado por CPU (emulación %.1f ms de %.1f)", core.fps(), emu, budget);
                    if (!cpuWarned) {
                        menu.toast("Rendimiento bajo por CPU (" + std::to_string((int)emu) + " ms): prueba Framebuffer "
                                   "por software desactivado, PGXP \"Solo memoria\" o el modo boost");
                        cpuWarned = true;
                    }
                } else {
                    menu.toast("Rendimiento bajo (" + std::to_string((int)core.fps()) + " fps): baja la resolución o el MSAA");
                }
            }
        }

        if (menu.screenshotRequested) { shotPending = true; menu.screenshotRequested = false; }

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

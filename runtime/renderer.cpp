// Lado do jogo do renderizador: grava os desenhos do quadro numa lista (render_queue.h), entrega para a thread de
// desenho e cuida do ritmo de 60 quadros/s, dos quadros pulados e dos eventos da janela.
#include "renderer.h"
#include "render_queue.h"
#include "gpu.h"
#include "input.h"
#include "kernel.h"
#include "platform.h"
#include "style_switch.h"
#include "touch_controls.h"
#include "video_player.h"
#include "xenos_texture.h"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

namespace renderer
{
    namespace
    {
        // ---- a fila: um quadro sendo gravado e outro sendo desenhado (ou esperando a vez) ----
        // os objetos usados pela thread de desenho não são destruídos na saída do programa
        Frame* const frames = new Frame[2];
        Frame* recording = nullptr;    // nulo num quadro pulado
        Frame* pending = nullptr;      // entregue, ainda não começado
        Frame* executing = nullptr;
        std::mutex& queueLock = *new std::mutex;
        std::condition_variable& queueChanged = *new std::condition_variable;
        std::thread* drawThread = nullptr;
        bool stopping = false;
        bool releaseContext = false, contextReleased = false;   // app em segundo plano (Android)
        bool singleThread = false;     // DMC3_SINGLE_THREAD=1: desenha na thread do jogo

        std::mutex statsLock;
        DrawStats drawStats;

        uint64_t presented = 0;        // último quadro apresentado; o que está sendo gravado é o seguinte
        uint64_t serial = 1;           // conta os quadros gravados
        uint64_t forcedDetail = 0;     // RequestScreenshot também detalha o quadro
        uint64_t textureDumpFrame = 0; // quadro pedido pelo F12: registra e grava as texturas
        std::mutex shotLock;
        std::string requestedShot;
        bool windowReady = false;

        void Run(const Frame& frame)
        {
            gl::Execute(frame);
            // DMC3_SLOW_TEST=<ms>: atraso artificial em cada quadro desenhado, para simular um aparelho com GPU ou driver
            // mais lento (os quadros pulados não têm esse custo, como num aparelho de verdade)
            static const int slowTest = getenv("DMC3_SLOW_TEST") ? atoi(getenv("DMC3_SLOW_TEST")) : 0;
            if (slowTest > 0)
                SDL_Delay(Uint32(slowTest));
        }

        void DrawLoop()
        {
            SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);
            gl::Attach();
            std::unique_lock guard(queueLock);
            for (;;)
            {
                queueChanged.wait(guard, [] { return pending || stopping || releaseContext; });
                if (stopping)
                    break;
                if (releaseContext)
                {
                    // o Android vai destruir a superfície da janela: solta o contexto até o app voltar
                    gl::Detach();
                    contextReleased = true;
                    queueChanged.notify_all();
                    queueChanged.wait(guard, [] { return !releaseContext || stopping; });
                    contextReleased = false;
                    if (stopping)
                        return;
                    gl::Attach();
                    continue;
                }
                executing = pending;
                pending = nullptr;
                guard.unlock();
                Run(*executing);
                guard.lock();
                executing = nullptr;
                queueChanged.notify_all();
            }
            gl::Detach();
        }

        void StopDrawThread()
        {
            if (!drawThread || drawThread->get_id() == std::this_thread::get_id())
                return;
            {
                std::lock_guard guard(queueLock);
                stopping = true;
            }
            queueChanged.notify_all();
            drawThread->join();
            drawThread = nullptr;
        }

        // chamado pelo SDL dentro do SDL_PollEvent, antes de o Android tirar a superfície da janela
        bool SDLCALL LifecycleWatch(void*, SDL_Event* e)
        {
            if (e->type == SDL_EVENT_WILL_ENTER_BACKGROUND)
            {
                std::unique_lock guard(queueLock);
                releaseContext = true;
                queueChanged.notify_all();
                queueChanged.wait(guard, [] { return contextReleased; });
            }
            else if (e->type == SDL_EVENT_DID_ENTER_FOREGROUND)
            {
                std::lock_guard guard(queueLock);
                releaseContext = false;
                queueChanged.notify_all();
            }
            return true;
        }

        Frame* FreeFrame()   // com queueLock
        {
            for (int i = 0; i < 2; i++)
                if (&frames[i] != pending && &frames[i] != executing)
                    return &frames[i];
            return nullptr;
        }

        void StartRecording(Frame* frame)
        {
            recording = frame;
            serial++;
            frame->Reset();
        }

        bool Detailed()
        {
            static uint64_t frame = [] { const char* e = getenv("DMC3_DEBUG_FRAME"); return e ? strtoull(e, nullptr, 10) : 0ull; }();
            return (frame && presented + 1 == frame) || (forcedDetail && presented + 1 == forcedDetail);
        }

        // ---- cópia e conferência da memória do console ----
        // Hash no formato do XXH3: 64 bytes por vez em quatro registradores de 128 bits (SSE no PC, NEON no celular).
        // Todo quadro ele passa por todos os vértices e índices desenhados.
        uint64_t HashBytes(const uint8_t* p, size_t bytes)
        {
            constexpr uint64_t K = 0x9E3779B97F4A7C15ull;
            alignas(16) static constexpr uint64_t Secret[8] = { 0xBE4BA423396CFEB8ull, 0x1CAD21F72C81017Cull, 0xDB979083E96DD4DEull,
                0x1F67B3B7A4A44072ull, 0x78E5C0CC4EE679CBull, 0x2172FFCC7DD05A82ull, 0x8E2443F7744608B8ull, 0x4C263A81E69035E0ull };
            simde__m128i acc[4], secret[4];
            for (int k = 0; k < 4; k++)
            {
                secret[k] = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(Secret + 2 * k));
                acc[k] = simde_mm_shuffle_epi32(secret[k], 0x1B);
            }
            auto stripe = [&](const uint8_t* from) {
                for (int k = 0; k < 4; k++)
                {
                    simde__m128i data = simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(from + 16 * k));
                    simde__m128i mixed = simde_mm_xor_si128(data, secret[k]);
                    simde__m128i product = simde_mm_mul_epu32(mixed, simde_mm_srli_epi64(mixed, 32));
                    acc[k] = simde_mm_add_epi64(acc[k], simde_mm_add_epi64(product, simde_mm_shuffle_epi32(data, 0x4E)));
                }
            };
            auto scramble = [&] {
                const simde__m128i prime = simde_mm_set1_epi32(int32_t(0x9E3779B1));
                for (int k = 0; k < 4; k++)
                {
                    simde__m128i a = simde_mm_xor_si128(simde_mm_xor_si128(acc[k], simde_mm_srli_epi64(acc[k], 47)), secret[k]);
                    simde__m128i high = simde_mm_mul_epu32(simde_mm_srli_epi64(a, 32), prime);
                    acc[k] = simde_mm_add_epi64(simde_mm_mul_epu32(a, prime), simde_mm_slli_epi64(high, 32));
                }
            };
            size_t i = 0;
            while (i + 64 <= bytes)
            {
                // a mistura a cada 1 KB faz a ordem dos blocos contar
                for (size_t end = std::min(bytes, i + 1024); i + 64 <= end; i += 64)
                    stripe(p + i);
                scramble();
            }
            if (i < bytes)
            {
                uint8_t rest[64] = {};
                memcpy(rest, p + i, bytes - i);
                stripe(rest);
                scramble();
            }
            alignas(16) uint64_t h[8];
            for (int k = 0; k < 4; k++)
                simde_mm_store_si128(reinterpret_cast<simde__m128i*>(h + 2 * k), acc[k]);
            uint64_t r = 1469598103934665603ull ^ bytes;
            for (uint64_t part : h)
                r = (r ^ part) * K, r ^= r >> 29;
            return r;
        }

        // palavras do console na ordem em que a GPU as vê (troca de bytes do fetch constant)
        void CopyWords(uint8_t* to, uint32_t address, size_t bytes, uint32_t endian)
        {
            const uint8_t* from = kernel::Guest<uint8_t>(address);
            size_t n = bytes / 4;
            auto each = [&](auto swap) {
                for (size_t i = 0; i < n; i++)
                {
                    uint32_t w;
                    memcpy(&w, from + 4 * i, 4);
                    w = swap(w);
                    memcpy(to + 4 * i, &w, 4);
                }
            };
            switch (endian)
            {
            case 1: each([](uint32_t w) { return ((w & 0x00FF00FF) << 8) | ((w >> 8) & 0x00FF00FF); }); break;
            case 2: each([](uint32_t w) { return __builtin_bswap32(w); }); break;
            case 3: each([](uint32_t w) { return (w << 16) | (w >> 16); }); break;
            default: memcpy(to, from, n * 4); break;
            }
        }

        // reserva bytes (alinhados em 4) no fim de um vetor do quadro e devolve a posição
        uint32_t Reserve(std::vector<uint8_t>& data, size_t bytes)
        {
            size_t offset = (data.size() + 3) & ~size_t(3);
            data.resize(offset + bytes);
            return uint32_t(offset);
        }

        // números dos buffers e texturas do lado do GL; um número liberado só volta a ser usado no quadro seguinte
        struct Handles
        {
            uint32_t next = 1;
            std::vector<uint32_t> available, waiting;

            uint32_t Take()
            {
                if (available.empty())
                    return next++;
                uint32_t h = available.back();
                available.pop_back();
                return h;
            }
            void Give(uint32_t h, std::vector<uint32_t>& freed)
            {
                freed.push_back(h);
                waiting.push_back(h);
            }
            void NextFrame()
            {
                available.insert(available.end(), waiting.begin(), waiting.end());
                waiting.clear();
            }
        };
        Handles bufferHandles, textureHandles;

        // ---- vértices e índices ----
        // As faixas de memória que os desenhos leem vão para a GPU como estão (só com a troca de bytes); o shader converte.
        // Cada faixa é conferida uma vez por quadro por um hash: a que se repete igual ganha um buffer fixo; a nova ou
        // reescrita vai com os dados do quadro (muitas são de um quadro só, como as partículas).
        struct Region
        {
            uint64_t hash = 0, checked = 0;
            uint32_t handle = 0;       // buffer fixo
            bool uploaded = false;     // ... com o conteúdo de hash
            uint32_t buffer = 0, offset = 0;   // onde está neste quadro
        };
        struct IndexRegion : Region
        {
            uint32_t lo = 0, hi = 0, count = 0, indexBytes = 2;
        };
        struct RegionKey
        {
            uint32_t address, size, kind;
            bool operator==(const RegionKey&) const = default;
        };
        struct RegionKeyHash
        {
            size_t operator()(const RegionKey& k) const
            {
                uint64_t h = (uint64_t(k.address) << 32 | k.size) * 0x9E3779B97F4A7C15ull;
                h = (h ^ (h >> 32) ^ k.kind) * 0x9E3779B97F4A7C15ull;
                return size_t(h ^ (h >> 32));
            }
        };
        std::unordered_map<RegionKey, Region, RegionKeyHash> vertexRegions;
        std::unordered_map<RegionKey, IndexRegion, RegionKeyHash> indexRegions;

        // write(destino) grava size bytes; devolve com r.buffer e r.offset preenchidos
        template<class Write>
        void Place(Region& r, uint64_t hash, size_t size, bool index, Write write)
        {
            Frame& f = *recording;
            bool same = r.checked != 0 && r.hash == hash;
            r.hash = hash;
            r.checked = serial;
            if (!same)
            {
                r.uploaded = false;
                r.buffer = 0;
                std::vector<uint8_t>& data = index ? f.indices : f.vertices;
                r.offset = Reserve(data, size);
                write(data.data() + r.offset);
                return;
            }
            if (!r.uploaded)
            {
                if (!r.handle)
                    r.handle = bufferHandles.Take();
                uint32_t offset = Reserve(f.bufferData, size);
                write(f.bufferData.data() + offset);
                f.buffers.push_back({ r.handle, offset, uint32_t(size), index });
                r.uploaded = true;
            }
            r.buffer = r.handle;
            r.offset = 0;
        }

        const Region& PlaceVertices(uint32_t address, uint32_t bytes, uint32_t endian)
        {
            Region& r = vertexRegions[{ address, bytes, endian }];
            if (r.checked != serial)
                Place(r, HashBytes(kernel::Guest<uint8_t>(address), bytes), bytes, false,
                    [&](uint8_t* to) { CopyWords(to, address, bytes, endian); });
            return r;
        }

        // índices relativos ao menor deles, em 16 bits quando cabe; quads viram pares de triângulos
        const IndexRegion& PlaceIndices(const IndexSource& s, uint32_t primitive)
        {
            IndexRegion& r = indexRegions[{ s.address, s.count, primitive << 1 | uint32_t(s.wide) }];
            if (r.checked == serial)
                return r;
            const uint8_t* source = kernel::Guest<uint8_t>(s.address);
            uint64_t hash = HashBytes(source, size_t(s.count) * (s.wide ? 4 : 2));
            const uint32_t restart = s.wide ? 0xFFFFFFFFu : 0xFFFFu;
            auto read = [&](uint32_t i) -> uint32_t {
                if (s.wide)
                {
                    uint32_t w;
                    memcpy(&w, source + 4 * i, 4);
                    return __builtin_bswap32(w);
                }
                uint16_t w;
                memcpy(&w, source + 2 * i, 2);
                return __builtin_bswap16(w);
            };
            if (r.checked == 0 || r.hash != hash)
            {
                r.lo = ~0u;
                r.hi = 0;
                for (uint32_t i = 0; i < s.count; i++)
                {
                    uint32_t index = read(i);
                    if (index == restart)
                        continue;
                    r.lo = std::min(r.lo, index);
                    r.hi = std::max(r.hi, index);
                }
                r.indexBytes = r.lo <= r.hi && r.hi - r.lo < 0xFFFF ? 2 : 4;
                r.count = primitive == 13 ? s.count / 4 * 6 : s.count;
            }
            if (r.lo > r.hi || r.hi - r.lo > 0x40000)
            {
                r.hash = hash;
                r.checked = serial;
                r.count = 0;
                return r;
            }
            Place(r, hash, size_t(r.count) * r.indexBytes, true, [&](uint8_t* to) {
                auto write = [&](uint32_t i, uint32_t index) {
                    uint32_t v = index == restart ? ~0u : index - r.lo;
                    if (r.indexBytes == 2)
                        reinterpret_cast<uint16_t*>(to)[i] = uint16_t(v);
                    else
                        reinterpret_cast<uint32_t*>(to)[i] = v;
                };
                if (primitive != 13)
                {
                    for (uint32_t i = 0; i < s.count; i++)
                        write(i, read(i));
                    return;
                }
                static const uint32_t Corners[6] = { 0, 1, 2, 0, 2, 3 };
                for (uint32_t i = 0; i < r.count; i++)
                    write(i, read(i / 6 * 4 + Corners[i % 6]));
            });
            return r;
        }

        void TrimCaches()
        {
            static uint64_t lastTrim = 0;
            if (serial < lastTrim + 60)
                return;
            lastTrim = serial;
            // as faixas fixas ficam 10 s sem uso; as de um quadro só, 1 s
            auto trim = [](auto& regions) {
                for (auto it = regions.begin(); it != regions.end();)
                {
                    const Region& r = it->second;
                    if (r.checked + (r.handle ? 600 : 60) >= serial)
                    {
                        ++it;
                        continue;
                    }
                    if (r.handle)
                        bufferHandles.Give(r.handle, recording->freedBuffers);
                    it = regions.erase(it);
                }
            };
            trim(vertexRegions);
            trim(indexRegions);
        }

        // ---- texturas ----
        std::unordered_map<uint32_t, bool> resolved;   // endereços que já receberam um Resolve (true = profundidade)

        struct CachedTexture
        {
            uint32_t handle = 0;
            uint64_t hash = 0;           // conteúdo inteiro
            uint64_t sparse = 0;         // amostra rápida (SparseSample)
            uint64_t born = 0, sampled = 0, checked = 0, used = 0;   // quadros (serial)
            bool rewritten = false;      // o jogo já mudou o conteúdo alguma vez
            size_t size = 0;             // na GPU
        };
        std::unordered_map<uint64_t, CachedTexture> textures;
        size_t textureMemory = 0;

        // 64 palavras de 8 bytes espalhadas pela textura
        uint64_t SparseSample(const uint8_t* p, size_t bytes)
        {
            uint64_t h = 1469598103934665603ull ^ bytes;
            size_t words = bytes / 8;
            if (!words)
                return h;
            for (size_t k = 0; k < 64; k++)
            {
                uint64_t w;
                memcpy(&w, p + (words * k / 64) * 8, 8);
                h = (h ^ w) * 0x9E3779B97F4A7C15ull;
            }
            return h ^ (h >> 29);
        }

        // Quando conferir se o jogo mudou uma textura: a amostra rápida pega as que ele reescreve inteiras, como a do texto
        // dos menus. Ela é feita a cada uso nas texturas novas ou que já mudaram alguma vez (podem mudar várias vezes no
        // mesmo quadro) e uma vez por quadro nas outras. O conteúdo inteiro é conferido de tempos em tempos, com um limite
        // de bytes por quadro para o custo não cair todo no mesmo.
        uint32_t TextureHandle(const Texture& t)
        {
            if (!xenos::TextureSupported(t.format) || t.width == 0 || t.height == 0)
            {
                static int warned = 0;
                if (warned++ < 16)
                    fprintf(stderr, "[gl] textura não suportada ainda: formato %u, %s, %ux%u em %08X\n", t.format,
                        t.tiled ? "tiled" : "linear", t.width, t.height, t.address);
                return 0;
            }
            uint64_t key = (uint64_t(t.address) << 32) ^ (uint64_t(t.width) << 16) ^ t.height ^ (uint64_t(t.format) << 58) ^
                (uint64_t(t.tiled) << 63) ^ (uint64_t(t.swizzle) << 40);
            CachedTexture& c = textures[key];
            if (c.handle && c.sampled == serial && !c.rewritten && c.born + 3 < serial)
            {
                c.used = serial;
                return c.handle;
            }
            const uint8_t* src = kernel::Guest<uint8_t>(t.address);
            size_t bytes = xenos::TextureBytes(t);
            uint64_t sparse = SparseSample(src, bytes);
            c.sampled = serial;
            bool sameSample = c.handle && c.sparse == sparse;
            constexpr size_t CheckBudget = 512 << 10;   // bytes conferidos por inteiro em cada quadro
            static uint64_t budgetSerial = 0;
            static size_t budgetUsed = 0;
            if (budgetSerial != serial)
            {
                budgetSerial = serial;
                budgetUsed = 0;
            }
            if (sameSample && (serial < c.checked + 30 || (budgetUsed && budgetUsed + bytes > CheckBudget)))
            {
                c.used = serial;
                return c.handle;
            }
            if (sameSample)
                budgetUsed += bytes;
            uint64_t started = platform::NowNs();
            uint64_t hash = HashBytes(src, bytes);
            c.sparse = sparse;
            c.checked = serial;
            if (c.handle && c.hash == hash)
            {
                gpu::profile.textures += platform::NowNs() - started;
                c.used = serial;
                return c.handle;
            }
            Frame& f = *recording;
            c.hash = hash;
            if (!c.handle)
            {
                c.born = serial;
                c.handle = textureHandles.Take();
                c.size = size_t(t.width) * t.height * 16 / 3;
                textureMemory += c.size;
            }
            else
            {
                c.rewritten = true;
                // desenhos anteriores deste quadro usam o conteúdo antigo: o novo vai para outra textura
                if (c.used == serial)
                {
                    textureHandles.Give(c.handle, f.freedTextures);
                    c.handle = textureHandles.Take();
                }
            }
            c.used = serial;
            if (f.textures.size() <= f.textureCount)
                f.textures.emplace_back();
            TextureUpload& u = f.textures[f.textureCount++];
            u.handle = c.handle;
            u.width = t.width;
            u.height = t.height;
            xenos::DecodeTexture(t, src, u.pixels);
            gpu::profile.textures += platform::NowNs() - started;
            return c.handle;
        }

        // acima de 256 MB de texturas, libera as que não aparecem há 10 s (fases anteriores)
        void TrimTextures()
        {
            static uint64_t lastTrim = 0;
            if (textureMemory < (size_t(256) << 20) || serial < lastTrim + 60)
                return;
            lastTrim = serial;
            for (auto it = textures.begin(); it != textures.end();)
            {
                if (it->second.used + 600 >= serial)
                {
                    ++it;
                    continue;
                }
                if (it->second.handle)
                    textureHandles.Give(it->second.handle, recording->freedTextures);
                textureMemory -= it->second.size;
                it = textures.erase(it);
            }
        }

        // diagnóstico (F12): registra a textura e grava a versão convertida em <DMC3_SCREENSHOT_DIR>/tex_<endereço>.rgba
        void DumpTexture(const Texture& t, uint32_t slot, uint64_t psKey)
        {
            static std::unordered_map<uint32_t, uint64_t> dumped;   // endereço -> quadro
            bool isResolved = resolved.count(t.address) != 0;
            fprintf(stderr, "[tex] PS %016llX T%u: %08X formato %u %ux%u pitch %u %s endian %u swizzle %03X clamp %u/%u filtro %u/%u/%u%s\n",
                (unsigned long long)psKey, slot, t.address, t.format, t.width, t.height, t.pitch, t.tiled ? "tiled" : "linear",
                t.endian, t.swizzle, t.clampX, t.clampY, t.magFilter, t.minFilter, t.mipFilter, isResolved ? " (resolvida)" : "");
            if (isResolved || dumped[t.address] == textureDumpFrame || !xenos::TextureSupported(t.format))
                return;
            dumped[t.address] = textureDumpFrame;
            std::vector<uint32_t> rgba;
            if (!xenos::DecodeTexture(t, kernel::Guest<uint8_t>(t.address), rgba))
                return;
            char path[512];
            snprintf(path, sizeof(path), "%s/tex_%08X_f%u_%ux%u.rgba", getenv("DMC3_SCREENSHOT_DIR") ? getenv("DMC3_SCREENSHOT_DIR") : ".",
                t.address, t.format, t.width, t.height);
            if (FILE* f = fopen(path, "wb"))
            {
                int w = int(t.width), h = int(t.height);
                fwrite("RGBA", 1, 4, f);
                fwrite(&w, 4, 1, f);
                fwrite(&h, 4, 1, f);
                for (int y = h - 1; y >= 0; y--)   // linhas de baixo para cima, como as capturas
                    fwrite(rgba.data() + size_t(y) * w, 4, w, f);
                fclose(f);
            }
        }

        // ---- desenhos ----
        // atributo a do vértice v em float (só os formatos float; diagnóstico e passadas de tela cheia)
        bool ReadFloats(const DrawCall& call, uint32_t a, uint32_t v, float out[4])
        {
            const xenos::VertexFetch& f = call.vs->fetches[a];
            uint32_t n = f.format == 36 ? 1 : f.format == 37 ? 2 : f.format == 57 ? 3 : f.format == 38 ? 4 : 0;
            out[0] = out[1] = out[2] = 0;
            out[3] = 1;
            CopyWords(reinterpret_cast<uint8_t*>(out), call.streams[a].base + (v * f.stride + f.offset) * 4, n * 4, call.streams[a].endian);
            return n != 0;
        }

        // o triângulo ou o retângulo (coordenadas de recorte com w = 1) cobre o recorte inteiro?
        bool CoversClip(uint32_t primitive, const float (*p)[4], bool triangle)
        {
            if (triangle)
            {
                // os quatro cantos do recorte dentro do triângulo
                for (int corner = 0; corner < 4; corner++)
                {
                    float x = corner & 1 ? 1.0f : -1.0f, y = corner & 2 ? 1.0f : -1.0f;
                    int positive = 0, negative = 0;
                    for (int i = 0; i < 3; i++)
                    {
                        const float* a = p[i];
                        const float* b = p[(i + 1) % 3];
                        float side = (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]);
                        positive += side >= 0;
                        negative += side <= 0;
                    }
                    if (positive != 3 && negative != 3)
                        return false;
                }
                return true;
            }
            // retângulo: os vértices opostos (0 e 3 na tira, 0 e 2 no leque e no quad) nos cantos opostos
            const float* a = p[0];
            const float* c = primitive == 6 ? p[3] : p[2];
            const float* b = p[1];
            const float* d = primitive == 6 ? p[2] : p[3];
            auto spans = [](float u, float v) { return std::min(u, v) <= -1 && std::max(u, v) >= 1; };
            bool corners = (b[0] == a[0] && b[1] == c[1] && d[0] == c[0] && d[1] == a[1]) ||
                (b[0] == c[0] && b[1] == a[1] && d[0] == a[0] && d[1] == c[1]);
            return corners && spans(a[0], c[0]) && spans(a[1], c[1]);
        }

        // o vértice v depois do shader de vértice (só com atributos float)
        bool Transform(const DrawCall& call, uint32_t v, xenos::VertexOutput& out)
        {
            float attributes[16][4];
            if (call.vs->fetches.size() > 16)
                return false;
            for (uint32_t a = 0; a < call.vs->fetches.size(); a++)
                if (!ReadFloats(call, a, v, attributes[a]))
                    return false;
            return xenos::RunVertex(*call.vs, call.constants, attributes, out);
        }

        // passada de tela cheia? (DrawCommand::covers, opaque e identity) Um triângulo ou quad que cobre o viewport inteiro,
        // sem testes; o shader de vértice é executado aqui para as contas serem as mesmas da GPU
        void Classify(const DrawCall& call, DrawCommand& d)
        {
            const RenderState& s = call.state;
            bool triangle = call.vertexCount == 3 && call.primitive >= 4 && call.primitive <= 6;
            bool quad = call.vertexCount == 4 && (call.primitive == 5 || call.primitive == 6 || call.primitive == 13);
            if ((!triangle && !quad) || call.indices.address || (s.colorMask & 7) == 0 || (s.blend.alphaTest && s.blend.alphaFunc != 7) ||
                call.ps->kills || (s.depthTest && s.depthFunc != 7) || s.cullFront || s.cullBack ||
                (s.stencil.enable && (s.stencil.func[0] != 7 || s.stencil.func[1] != 7)))
                return;
            // mistura que ignora o que já está no alvo: fator de destino zero, soma, e fator de origem que não lê o destino
            auto ignoresTarget = [](uint32_t c) {
                uint32_t source = c & 0x1F;
                return ((c >> 8) & 0x1F) == 0 && ((c >> 5) & 7) == 0 && (source < 8 || (source >= 12 && source <= 15));
            };
            bool opaque = (s.colorMask & 7) == 7 &&
                (!s.blend.enable || (ignoresTarget(s.blend.control) && ignoresTarget(s.blend.control >> 16)));
            // a que mistura só interessa se lê uma imagem resolvida (que pode ser o próprio alvo)
            bool readsImage = false;
            for (uint32_t mask = call.ps->textureMask; mask; mask &= mask - 1)
                readsImage |= resolved.count(call.textures[__builtin_ctz(mask)].address) != 0;
            if (!opaque && !readsImage)
                return;
            xenos::VertexOutput o[4];
            float p[4][4];
            for (uint32_t v = 0; v < call.vertexCount; v++)
            {
                if (!Transform(call, call.first + v, o[v]))
                    return;
                memcpy(p[v], o[v].position, 16);
                if (p[v][3] != 1 || !(p[v][2] >= 0 && p[v][2] <= 1))
                    return;
            }
            if (!CoversClip(call.primitive, p, triangle))
                return;
            d.covers = true;
            d.opaque = opaque;
            if (call.ps->copySlot < 0 || !s.viewport)
                return;
            // a linha 0 da imagem fica em cima (y = 1 no recorte do console); tolerância de 1/512 de texel
            const Texture& t = call.textures[call.ps->copySlot];
            d.identity = s.viewportX == 0 && s.viewportY == 0 && s.viewportW == float(t.width) && s.viewportH == float(t.height);
            for (uint32_t v = 0; v < call.vertexCount && d.identity; v++)
            {
                const float* uv = o[v].interpolators[call.ps->copyCoords];
                d.identity = std::fabs(uv[0] * 2 - 1 - p[v][0]) * float(t.width) < 1.0f / 256 &&
                    std::fabs(1 - uv[1] * 2 - p[v][1]) * float(t.height) < 1.0f / 256;
            }
        }

        // DrawVerticesUP com triângulos: vira lista de triângulos com índices de 16 bits, para os desenhos seguidos com o
        // mesmo estado (HUD, texto, partículas) serem juntados num só
        struct MergeState
        {
            bool possible = false;       // o último comando do quadro pode crescer
            uint32_t vertices = 0;       // vértices que ele já tem
            size_t end = 0;              // fim dos vértices dele em Frame::vertices
        } merge;

        // índices de triângulos para count vértices em ordem, a partir do vértice base
        void AppendTriangles(uint32_t primitive, uint32_t count, uint32_t base)
        {
            std::vector<uint8_t>& data = recording->indices;
            uint32_t n = primitive == 4 ? count / 3 * 3 : primitive == 13 ? count / 4 * 6 : count < 3 ? 0 : (count - 2) * 3;
            size_t offset = data.size();
            data.resize(offset + n * 2);
            uint16_t* out = reinterpret_cast<uint16_t*>(data.data() + offset);
            auto put = [&](uint32_t a, uint32_t b, uint32_t c) {
                *out++ = uint16_t(base + a);
                *out++ = uint16_t(base + b);
                *out++ = uint16_t(base + c);
            };
            switch (primitive)
            {
            case 4:
                for (uint32_t i = 0; i + 2 < count; i += 3)
                    put(i, i + 1, i + 2);
                break;
            case 5:
                for (uint32_t i = 0; i + 2 < count; i++)
                    put(0, i + 1, i + 2);
                break;
            case 6:
                for (uint32_t i = 0; i + 2 < count; i++)
                    i & 1 ? put(i + 1, i, i + 2) : put(i, i + 1, i + 2);
                break;
            default:
                for (uint32_t i = 0; i + 3 < count; i += 4)
                {
                    put(i, i + 1, i + 2);
                    put(i, i + 2, i + 3);
                }
                break;
            }
        }

        // quads sem índices de um buffer do jogo: 0,1,2, 0,2,3, 4,5,6, 4,6,7... num buffer fixo
        uint32_t QuadIndices()
        {
            static uint32_t handle = 0;
            if (handle)
                return handle;
            handle = bufferHandles.Take();
            constexpr uint32_t Count = 65536 / 4 * 6 - 6;   // 0xFFFF é o índice que reinicia as tiras
            uint32_t offset = Reserve(recording->bufferData, Count * 2);
            uint16_t* out = reinterpret_cast<uint16_t*>(recording->bufferData.data() + offset);
            for (uint32_t i = 0; i < Count / 6 * 4; i += 4)
                for (uint32_t corner : { 0u, 1u, 2u, 0u, 2u, 3u })
                    *out++ = uint16_t(i + corner);
            recording->buffers.push_back({ handle, offset, Count * 2, true });
            return handle;
        }

        void DebugDraw(const DrawCall& call, const DrawCommand& d)
        {
            const RenderState& s = call.state;
            float a0[4] = {};
            uint32_t first = call.indices.address ? 0 : call.first;
            if (!call.vs->fetches.empty())
                ReadFloats(call, 0, first, a0);
            fprintf(stderr, "[debug] desenho: prim %u, %u vértices, %u índices, %zu atributos, RT %08X %ux%u DS %08X, viewport %s "
                "%.0f,%.0f %.0fx%.0f, blend %d %08X cte (%.2f %.2f %.2f %.2f), alfa %d/%u, z %d/%d f%u, cull %d%d, máscara %X, "
                "a0 (%.3f %.3f %.3f %.3f)%s, PS %016llX\n",
                call.primitive, call.vertexCount, call.indices.count, call.vs->fetches.size(), call.target.color,
                call.target.width, call.target.height, call.target.depth, s.viewport ? "sim" : "não",
                s.viewportX, s.viewportY, s.viewportW, s.viewportH, s.blend.enable, s.blend.control, s.blend.constant[0],
                s.blend.constant[1], s.blend.constant[2], s.blend.constant[3], s.blend.alphaTest, s.blend.alphaFunc, s.depthTest,
                s.depthWrite, s.depthFunc, s.cullFront, s.cullBack, s.colorMask, a0[0], a0[1], a0[2], a0[3],
                d.identity ? ", cópia 1:1" : d.opaque ? ", cobre a tela" : d.covers ? ", cobre a tela com mistura" : "",
                (unsigned long long)call.psKey);
            for (uint32_t mask = call.ps->textureMask; mask; mask &= mask - 1)
                if (uint32_t address = call.textures[__builtin_ctz(mask)].address; resolved.count(address))
                    fprintf(stderr, "[debug]   lê a imagem %08X (T%d)\n", address, __builtin_ctz(mask));
            for (uint32_t v = 0; first == call.first && !call.indices.address && v < std::min(call.vertexCount, 4u) && call.vertexCount <= 4; v++)
            {
                xenos::VertexOutput o;
                const float* p = o.position;
                if (Transform(call, first + v, o))
                    fprintf(stderr, "%s(%.4f %.4f %.4f %.4f)%s", v ? " " : "[debug]   recorte: ", p[0], p[1], p[2], p[3],
                        v + 1 == std::min(call.vertexCount, 4u) ? "\n" : "");
            }
            if (s.stencil.enable)
            {
                const StencilState& st = s.stencil;
                fprintf(stderr, "[debug]   stencil: frente f%u op %u/%u/%u ref %02X máscara %02X escrita %02X; verso f%u op %u/%u/%u ref %02X "
                    "máscara %02X escrita %02X; z função %u\n", st.func[0], st.fail[0], st.depthFail[0], st.pass[0], st.ref[0], st.mask[0],
                    st.writeMask[0], st.func[1], st.fail[1], st.depthFail[1], st.pass[1], st.ref[1], st.mask[1], st.writeMask[1],
                    s.depthFunc);
            }
            // DMC3_DEBUG_VERTICES: nos quadros detalhados, os atributos float dos primeiros vértices de cada desenho
            static const bool debugVertices = getenv("DMC3_DEBUG_VERTICES") != nullptr;
            for (uint32_t v = 0; debugVertices && v < std::min(call.vertexCount, 4u); v++)
            {
                fprintf(stderr, "[debug]   vértice %u:", v);
                for (uint32_t a = 0; a < call.vs->fetches.size(); a++)
                {
                    float f[4];
                    if (ReadFloats(call, a, first + v, f))
                        fprintf(stderr, " a%u (%.3f %.3f %.3f %.3f)", a, f[0], f[1], f[2], f[3]);
                }
                fprintf(stderr, "\n");
            }
        }
    }

    void EnsureWindow()
    {
        if (windowReady)
            return;
        windowReady = true;
        gl::Create();
        singleThread = getenv("DMC3_SINGLE_THREAD") != nullptr;
        StartRecording(&frames[0]);
        if (singleThread)
        {
            gl::Attach();
            return;
        }
        SDL_AddEventWatch(LifecycleWatch, nullptr);
        drawThread = new std::thread(DrawLoop);
        std::atexit(StopDrawThread);
    }

    bool SkippingFrame()
    {
        return windowReady && !recording;
    }

    void Clear(const Target& target, uint32_t flags, const float color[4], float z, uint32_t stencil)
    {
        EnsureWindow();
        if (!recording)
            return;
        ClearCommand c;
        c.target = target;
        c.flags = flags;
        memcpy(c.color, color, sizeof(c.color));
        c.z = z;
        c.stencil = stencil;
        recording->commands.push_back({ Command::Clear, uint32_t(recording->clears.size()) });
        recording->clears.push_back(c);
        merge.possible = false;
        if (Detailed())
            fprintf(stderr, "[debug] clear %X de %08X/%08X\n", flags, target.color, target.depth);
    }

    void Resolve(const Target& target, uint32_t destAddress, uint32_t destWidth, uint32_t destHeight, bool depth)
    {
        EnsureWindow();
        if (!recording || (depth ? !target.depth : !target.color))
            return;
        if (Detailed())
            fprintf(stderr, "[debug] resolve de %s de %08X (%ux%u) para %08X (%ux%u)\n", depth ? "profundidade" : "cor",
                depth ? target.depth : target.color, target.width, target.height, destAddress, destWidth, destHeight);
        recording->commands.push_back({ Command::Resolve, uint32_t(recording->resolves.size()) });
        recording->resolves.push_back({ target, destAddress, destWidth, destHeight, depth });
        if (resolved.count(destAddress) == 0)
            fprintf(stderr, "[gl] quadro %llu: primeiro resolve de %08X para %08X (%ux%u%s)\n", (unsigned long long)presented + 1,
                depth ? target.depth : target.color, destAddress, destWidth, destHeight, depth ? ", profundidade" : "");
        resolved[destAddress] = depth;
        merge.possible = false;
    }

    void Draw(const DrawCall& call)
    {
        EnsureWindow();
        if (!recording || !call.vs || !call.ps || (!call.target.color && !call.target.depth))
            return;
        uint32_t primitive = call.primitive;
        if ((primitive < 1 || primitive > 6) && primitive != 13)
        {
            static int warned = 0;
            if (warned++ < 8)
                fprintf(stderr, "[gl] tipo de primitiva %u ainda não suportado\n", primitive);
            return;
        }
        Frame& f = *recording;
        uint32_t first = call.first, vertexCount = call.vertexCount;
        DrawCommand d;
        if (call.indices.address)
        {
            const IndexRegion& r = PlaceIndices(call.indices, primitive);
            if (r.count == 0)
                return;
            first = r.lo + call.indices.baseVertex;
            vertexCount = r.hi - r.lo + 1;
            d.indexBuffer = r.buffer;
            d.indexOffset = r.offset;
            d.indexBytes = r.indexBytes;
            d.count = r.count;
        }
        if (vertexCount == 0)
            return;
        Classify(call, d);
        if (Detailed())
            DebugDraw(call, d);

        d.vs = call.vs;
        d.ps = call.ps;
        d.vsKey = call.vsKey;
        d.psKey = call.psKey;
        memcpy(d.bools, call.bools, sizeof(d.bools));
        d.state = call.state;
        d.target = call.target;

        // texturas
        d.textures = uint32_t(f.bindings.size());
        for (uint32_t mask = call.ps->textureMask; mask; mask &= mask - 1)
        {
            uint32_t slot = uint32_t(__builtin_ctz(mask));
            const Texture& t = call.textures[slot];
            TextureBinding b;
            b.slot = slot;
            if (resolved.count(t.address))
                b.address = t.address;
            else
                b.handle = TextureHandle(t);
            b.width = uint16_t(t.width);
            b.height = uint16_t(t.height);
            b.clampX = t.clampX;
            b.clampY = t.clampY;
            b.magFilter = t.magFilter;
            b.minFilter = t.minFilter;
            b.mipFilter = t.mipFilter;
            f.bindings.push_back(b);
            if (textureDumpFrame && presented + 1 == textureDumpFrame)
                DumpTexture(t, slot, call.psKey);
        }
        d.textureCount = uint32_t(f.bindings.size()) - d.textures;

        // constantes: iguais às do desenho anterior ficam no mesmo lugar
        DrawCommand* last = f.commands.empty() || f.commands.back().type != Command::Draw ? nullptr : &f.draws.back();
        size_t constants = size_t(call.vs->constantCount + call.ps->constantCount) * 4;
        bool sameShaders = last && last->vs == d.vs && last->ps == d.ps;
        if (sameShaders && memcmp(f.constants.data() + size_t(last->constants) * 4, call.constants, constants * 4) == 0)
        {
            d.constants = last->constants;
        }
        else
        {
            d.constants = uint32_t(f.constants.size() / 4);
            f.constants.insert(f.constants.end(), call.constants, call.constants + constants);
        }

        const std::vector<xenos::VertexFetch>& fetches = call.vs->fetches;
        uint32_t fetchCount = std::min<uint32_t>(uint32_t(fetches.size()), 16);
        bool immediate = fetchCount > 0;
        for (uint32_t i = 0; i < fetchCount; i++)
            immediate &= call.streams[i].immediate && fetches[i].stride && fetches[i].stride == fetches[0].stride &&
                call.streams[i].base == call.streams[0].base;
        bool triangles = primitive >= 4;

        if (immediate && triangles && !d.indexBytes && vertexCount < 0xFFFF)
        {
            uint32_t stride = fetches[0].stride * 4;
            uint32_t source = call.streams[0].base + first * stride;
            bool append = merge.possible && sameShaders && last->constants == d.constants && merge.end == f.vertices.size() &&
                merge.vertices + vertexCount < 0xFFFF && last->textureCount == d.textureCount && last->state == d.state &&
                last->target == d.target && memcmp(last->bools, d.bools, sizeof(d.bools)) == 0 &&
                std::equal(f.bindings.begin() + last->textures, f.bindings.begin() + last->textures + last->textureCount,
                    f.bindings.begin() + d.textures);
            uint32_t offset = Reserve(f.vertices, size_t(vertexCount) * stride);
            CopyWords(f.vertices.data() + offset, source, size_t(vertexCount) * stride, call.streams[0].endian);
            merge.end = f.vertices.size();
            if (append)
            {
                size_t before = f.indices.size();
                AppendTriangles(primitive, vertexCount, merge.vertices);
                last->count += uint32_t((f.indices.size() - before) / 2);
                last->identity = false;
                last->covers &= last->opaque;
                merge.vertices += vertexCount;
                f.bindings.resize(d.textures);
                gpu::profile.merged++;
                return;
            }
            d.primitive = 4;
            d.indexBytes = 2;
            d.indexOffset = Reserve(f.indices, 0);
            AppendTriangles(primitive, vertexCount, 0);
            d.count = uint32_t((f.indices.size() - d.indexOffset) / 2);
            d.attributes = uint32_t(f.attributes.size());
            for (uint32_t i = 0; i < fetchCount; i++)
                f.attributes.push_back({ 0, offset + fetches[i].offset * 4, uint16_t(stride), uint8_t(fetches[i].format), fetches[i].isSigned });
            merge.possible = true;
            merge.vertices = vertexCount;
        }
        else
        {
            merge.possible = false;
            d.primitive = primitive == 13 ? 4 : primitive;
            if (!d.indexBytes)
            {
                d.count = vertexCount;
                if (primitive == 13)
                {
                    if (vertexCount > 65532)
                    {
                        static int warned = 0;
                        if (warned++ < 4)
                            fprintf(stderr, "[gl] %u vértices em quads sem índices: só os primeiros 65532 são desenhados\n", vertexCount);
                        vertexCount = 65532;
                    }
                    d.indexBuffer = QuadIndices();
                    d.indexBytes = 2;
                    d.count = vertexCount / 4 * 6;
                }
            }
            d.attributes = uint32_t(f.attributes.size());
            for (uint32_t i = 0; i < fetchCount; i++)
            {
                const xenos::VertexFetch& a = fetches[i];
                const VertexSource& s = call.streams[i];
                uint32_t words = xenos::VertexComponents(a.format);
                words = a.format == 6 || a.format == 7 || a.format == 25 || a.format == 31 ? 1 : a.format == 26 || a.format == 32 ? 2 : words;
                Attribute out{ 0, 0, uint16_t(a.stride * 4), uint8_t(a.format), a.isSigned };
                if (a.stride == 0)
                {
                    // o mesmo valor em todos os vértices
                    out.stride = uint16_t(words * 4);
                    out.offset = Reserve(f.vertices, size_t(vertexCount) * words * 4);
                    for (uint32_t v = 0; v < vertexCount; v++)
                        CopyWords(f.vertices.data() + out.offset + size_t(v) * words * 4, s.base + a.offset * 4, words * 4, s.endian);
                }
                else
                {
                    // atributos intercalados usam a mesma faixa (a primeira do desenho com a mesma origem)
                    uint32_t same = 0;
                    while (same < i && !(call.streams[same].base == s.base && call.streams[same].endian == s.endian && fetches[same].stride == a.stride))
                        same++;
                    if (same < i)
                    {
                        Attribute& other = f.attributes[d.attributes + same];
                        out.buffer = other.buffer;
                        out.offset = other.offset - fetches[same].offset * 4 + a.offset * 4;
                    }
                    else
                    {
                        uint32_t end = vertexCount * a.stride;   // em palavras, contando atributos que passem do último vértice
                        for (uint32_t k = i; k < fetchCount; k++)
                            if (call.streams[k].base == s.base && fetches[k].stride == a.stride)
                                end = std::max(end, (vertexCount - 1) * a.stride + fetches[k].offset + 4);
                        uint32_t address = s.base + first * a.stride * 4;
                        if (s.immediate)
                        {
                            out.offset = Reserve(f.vertices, size_t(end) * 4);
                            CopyWords(f.vertices.data() + out.offset, address, size_t(end) * 4, s.endian);
                        }
                        else
                        {
                            const Region& r = PlaceVertices(address, end * 4, s.endian);
                            out.buffer = r.buffer;
                            out.offset = r.offset;
                        }
                        out.offset += a.offset * 4;
                    }
                }
                f.attributes.push_back(out);
            }
        }
        f.commands.push_back({ Command::Draw, uint32_t(f.draws.size()) });
        f.draws.push_back(d);
    }

    void RequestScreenshot(const char* name)
    {
        std::lock_guard guard(shotLock);
        requestedShot = name;
        forcedDetail = presented + 1;
        if (getenv("DMC3_DUMP_TEXTURES"))   // as capturas pedidas pelo código também registram as texturas
            textureDumpFrame = presented + 1;
    }

    bool DetailedFrame()
    {
        return Detailed();
    }

    DrawStats TakeDrawStats()
    {
        std::lock_guard guard(statsLock);
        DrawStats s = drawStats;
        drawStats = {};
        return s;
    }

    void AddDrawStats(const DrawStats& s)
    {
        std::lock_guard guard(statsLock);
        drawStats.frames += s.frames;
        drawStats.draw += s.draw;
        drawStats.swap += s.swap;
        drawStats.uploadBytes += s.uploadBytes;
        drawStats.copies += s.copies;
        drawStats.copiesAvoided += s.copiesAvoided;
        drawStats.passes += s.passes;
        drawStats.traffic += s.traffic;
    }

    namespace
    {
        // o que vai por cima da imagem do jogo, e os pedidos de captura
        void FinishFrame(Frame& f, uint64_t number, uint32_t frontBuffer)
        {
            f.number = number;
            f.frontBuffer = frontBuffer;
            f.detailed = Detailed();
            gl::WindowSize(f.windowWidth, f.windowHeight);
            f.displayMode = touch::DisplayMode();
            f.scale = touch::ResolutionScale();
            f.video = videoplayer::Frame(f.videoPixels, f.videoWidth, f.videoHeight, f.videoAspect, f.videoFresh);
            uint64_t when;
            if (style::LastChange(f.bannerStyle, when) && style::DanteActive())
                f.bannerTime = float(double(SDL_GetTicksNS() - when) / 1e9);
            static std::vector<float> overlay;
            touch::BuildOverlay(f.windowWidth, f.windowHeight, overlay);
            f.overlayCount = uint32_t(overlay.size() / 6);
            if (f.overlayCount)
            {
                f.overlayOffset = Reserve(f.vertices, overlay.size() * sizeof(float));
                memcpy(f.vertices.data() + f.overlayOffset, overlay.data(), overlay.size() * sizeof(float));
            }
            static const bool detectBlack = getenv("DMC3_DETECT_BLACK") != nullptr;
            f.detectBlack = detectBlack && style::DanteActive();

            static const std::string shotDir = getenv("DMC3_SCREENSHOT_DIR") ? getenv("DMC3_SCREENSHOT_DIR") : ".";
            {
                std::lock_guard guard(shotLock);
                if (!requestedShot.empty())
                    f.screenshots.push_back(shotDir + "/" + requestedShot + ".rgba");
                requestedShot.clear();
            }
            // DMC3_SCREENSHOT=<quadro>[,<quadro>...]: grava <DMC3_SCREENSHOT_DIR ou .>/shot_<quadro>.rgba
            static const char* list = getenv("DMC3_SCREENSHOT");
            for (const char* p = list; p && *p;)
            {
                char* end;
                unsigned long long n = strtoull(p, &end, 10);
                if (n == number)
                    f.screenshots.push_back(shotDir + "/shot_" + std::to_string(n) + ".rgba");
                p = *end ? end + 1 : end;
            }
        }

        void Submit(Frame& f)
        {
            if (singleThread)
            {
                Run(f);
                return;
            }
            std::unique_lock guard(queueLock);
            queueChanged.wait(guard, [] { return !pending; });
            pending = &f;
            queueChanged.notify_all();
        }
    }

    // ---- ritmo e quadros pulados ----
    // O jogo anda por quadro de 60 Hz (as cutscenes em tempo real também), mas o áudio anda pelo relógio. Num aparelho que
    // não sustenta 60 quadros/s, cada quadro atrasado deixaria a imagem para trás do som. Por isso o quadro seguinte é
    // processado sem desenhar (Draw, Clear e Resolve não gravam nada) quando a thread de desenho ainda não deu conta dos
    // anteriores ou quando o próprio jogo atrasou: a imagem perde quadros, mas o jogo continua no tempo certo.
    void Present(uint64_t frame, uint32_t frontBuffer)
    {
        EnsureWindow();
        static uint32_t skippedInRow = 0;
        if (recording)
        {
            TrimCaches();
            TrimTextures();
            FinishFrame(*recording, frame, frontBuffer);
            Submit(*recording);
            recording = nullptr;
            bufferHandles.NextFrame();
            textureHandles.NextFrame();
            merge.possible = false;
            skippedInRow = 0;
        }
        else
        {
            gpu::profile.skipped++;
            skippedInRow++;
        }
        presented = frame;

        // o relógio ideal avança 1/60 s por quadro. Adiantado, espera; atrasado, guarda o atraso (até 250 ms; mais que
        // isso é carregamento ou pausa, e o relógio recomeça)
        static uint64_t ideal = 0;
        static const bool noPacing = getenv("DMC3_NO_PACING") != nullptr;   // medições e testes: sem esperar
        constexpr uint64_t FrameNs = 1000000000ull / 60, MaxDebt = 250000000ull;
        uint64_t now = SDL_GetTicksNS();
        ideal = ideal && now < ideal + FrameNs + MaxDebt && !noPacing ? ideal + FrameNs : now;
        if (now < ideal)
            SDL_DelayPrecise(ideal - now);

        {
            const bool canSkip = touch::FrameSkip() && !noPacing;
            std::unique_lock guard(queueLock);
            // atrasado mais de um quadro: até 2 seguidos sem desenhar (3 se o atraso já é grande)
            uint64_t late = now > ideal ? now - ideal : 0;
            bool behind = late > FrameNs && skippedInRow < (late > 3 * FrameNs ? 3u : 2u);
            // a thread de desenho ocupada: espera um pouco e segue sem ela, por até 100 ms
            if (!FreeFrame() && !(canSkip && behind))
            {
                auto ready = [] { return FreeFrame() != nullptr; };
                if (canSkip && skippedInRow < 6)
                    queueChanged.wait_for(guard, std::chrono::milliseconds(4), ready);
                else
                    queueChanged.wait(guard, ready);
            }
            Frame* next = FreeFrame();
            guard.unlock();
            if (next && !(canSkip && behind))
                StartRecording(next);
        }

        SDL_Event e;
        while (SDL_PollEvent(&e))
        {
            if (e.type == SDL_EVENT_QUIT)
            {
                fprintf(stderr, "[gl] janela fechada\n");
                fflush(stderr);
                StopDrawThread();
                std::exit(0);
            }
            if (e.type == SDL_EVENT_KEY_DOWN && !e.key.repeat && (e.key.scancode == SDL_SCANCODE_F12 || e.key.scancode == SDL_SCANCODE_P || e.key.scancode == SDL_SCANCODE_PRINTSCREEN))
            {
                char name[64];
                snprintf(name, sizeof(name), "f12_%llu", (unsigned long long)frame + 1);
                fprintf(stderr, "[gl] F12: capturando o quadro %llu\n", (unsigned long long)frame + 1);
                RequestScreenshot(name);
                textureDumpFrame = frame + 1;
            }
            input::HandleEvent(e);
        }
        input::Update(frame);
    }
}

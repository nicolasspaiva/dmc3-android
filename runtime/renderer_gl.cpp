// Lado do OpenGL do renderizador (3.3 core no PC, ES 3.0 no Android), na thread de desenho: executa a lista de comandos
// de cada quadro (render_queue.h) e apresenta na janela.
#include "render_queue.h"
#include "platform.h"
#include "style_names.h"

#include <SDL3/SDL.h>
#ifdef __ANDROID__
#include <GLES3/gl32.h>   // OpenGL ES do NDK: funções ligadas direto (libGLESv3)
#define DMC3_GLES 1
#else
#include <SDL3/SDL_opengl.h>
#endif

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <map>
#include <string>
#include <unordered_map>

namespace renderer
{
    namespace
    {
        SDL_Window* window = nullptr;
        SDL_GLContext context = nullptr;
        GLuint vao = 0, whiteTexture = 0;
        // tamanho da janela (no Android, a tela inteira) e a área 16:9 onde a imagem do jogo aparece
        int WindowWidth = 1280, WindowHeight = 720;
        int OutX = 0, OutY = 0, OutW = 1280, OutH = 720;
        DrawStats stats;               // do quadro atual
        std::string& cacheDir = *new std::string;   // programas já compilados (OpenGL ES)

#ifndef DMC3_GLES
        // funções do OpenGL acima da 1.1, carregadas pelo SDL (no OpenGL ES do Android elas vêm direto da biblioteca)
#define GL_FUNCTIONS(X)                                                       \
        X(PFNGLCREATESHADERPROC, glCreateShader)                              \
        X(PFNGLSHADERSOURCEPROC, glShaderSource)                              \
        X(PFNGLCOMPILESHADERPROC, glCompileShader)                            \
        X(PFNGLGETSHADERIVPROC, glGetShaderiv)                                \
        X(PFNGLGETSHADERINFOLOGPROC, glGetShaderInfoLog)                      \
        X(PFNGLDELETESHADERPROC, glDeleteShader)                              \
        X(PFNGLCREATEPROGRAMPROC, glCreateProgram)                            \
        X(PFNGLATTACHSHADERPROC, glAttachShader)                              \
        X(PFNGLLINKPROGRAMPROC, glLinkProgram)                                \
        X(PFNGLGETPROGRAMIVPROC, glGetProgramiv)                              \
        X(PFNGLGETPROGRAMINFOLOGPROC, glGetProgramInfoLog)                    \
        X(PFNGLUSEPROGRAMPROC, glUseProgram)                                  \
        X(PFNGLGETUNIFORMLOCATIONPROC, glGetUniformLocation)                  \
        X(PFNGLUNIFORM1IPROC, glUniform1i)                                    \
        X(PFNGLUNIFORM1FPROC, glUniform1f)                                    \
        X(PFNGLUNIFORM2FPROC, glUniform2f)                                    \
        X(PFNGLUNIFORM4FVPROC, glUniform4fv)                                  \
        X(PFNGLUNIFORM4FPROC, glUniform4f)                                    \
        X(PFNGLUNIFORM1UIVPROC, glUniform1uiv)                                \
        X(PFNGLGENVERTEXARRAYSPROC, glGenVertexArrays)                        \
        X(PFNGLBINDVERTEXARRAYPROC, glBindVertexArray)                        \
        X(PFNGLGENBUFFERSPROC, glGenBuffers)                                  \
        X(PFNGLDELETEBUFFERSPROC, glDeleteBuffers)                            \
        X(PFNGLBINDBUFFERPROC, glBindBuffer)                                  \
        X(PFNGLBUFFERDATAPROC, glBufferData)                                  \
        X(PFNGLVERTEXATTRIBPOINTERPROC, glVertexAttribPointer)                \
        X(PFNGLENABLEVERTEXATTRIBARRAYPROC, glEnableVertexAttribArray)        \
        X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, glDisableVertexAttribArray)      \
        X(PFNGLBLENDFUNCSEPARATEPROC, glBlendFuncSeparate)                    \
        X(PFNGLBLENDEQUATIONSEPARATEPROC, glBlendEquationSeparate)            \
        X(PFNGLBLENDCOLORPROC, glBlendColor)                                  \
        X(PFNGLSTENCILFUNCSEPARATEPROC, glStencilFuncSeparate)                \
        X(PFNGLSTENCILOPSEPARATEPROC, glStencilOpSeparate)                    \
        X(PFNGLSTENCILMASKSEPARATEPROC, glStencilMaskSeparate)                \
        X(PFNGLGENSAMPLERSPROC, glGenSamplers)                                \
        X(PFNGLBINDSAMPLERPROC, glBindSampler)                                \
        X(PFNGLSAMPLERPARAMETERIPROC, glSamplerParameteri)                    \
        X(PFNGLGENERATEMIPMAPPROC, glGenerateMipmap)                          \
        X(PFNGLACTIVETEXTUREPROC, glActiveTexture)                            \
        X(PFNGLGENFRAMEBUFFERSPROC, glGenFramebuffers)                        \
        X(PFNGLBINDFRAMEBUFFERPROC, glBindFramebuffer)                        \
        X(PFNGLFRAMEBUFFERTEXTURE2DPROC, glFramebufferTexture2D)              \
        X(PFNGLDELETEFRAMEBUFFERSPROC, glDeleteFramebuffers)                  \
        X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, glCheckFramebufferStatus)          \
        X(PFNGLDRAWBUFFERSPROC, glDrawBuffers)                                \
        X(PFNGLBLITFRAMEBUFFERPROC, glBlitFramebuffer)                        \
        X(PFNGLPRIMITIVERESTARTINDEXPROC, glPrimitiveRestartIndex)            \
        X(PFNGLDEPTHRANGEFPROC, glDepthRangef)                                \
        X(PFNGLCLEARDEPTHFPROC, glClearDepthf)

#define DECLARE(type, name) type name = nullptr;
        GL_FUNCTIONS(DECLARE)
#undef DECLARE
#endif

#ifdef DMC3_GLES
        const char* Header = "#version 300 es\nprecision highp float;\nprecision highp int;\nprecision highp sampler2D;\n";
#else
        const char* Header = "#version 330 core\n";
#endif

        GLuint Compile(GLenum type, const std::string& body, uint64_t key)
        {
            std::string source = Header + body;
            const char* text = source.c_str();
            GLuint s = glCreateShader(type);
            glShaderSource(s, 1, &text, nullptr);
            glCompileShader(s);
            GLint ok = 0;
            glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
            if (!ok)
            {
                char log[4096];
                glGetShaderInfoLog(s, sizeof(log), nullptr, log);
                fprintf(stderr, "[gl] erro no shader %016llX: %s\n", (unsigned long long)key, log);
                if (getenv("DMC3_LOG_SHADERS"))
                    fprintf(stderr, "%s\n", source.c_str());
            }
            return s;
        }

        GLuint Link(const std::string& vsBody, const std::string& psBody, uint64_t vsKey, uint64_t psKey, bool& ok)
        {
            GLuint id = glCreateProgram();
            GLuint vs = Compile(GL_VERTEX_SHADER, vsBody, vsKey);
            GLuint ps = Compile(GL_FRAGMENT_SHADER, psBody, psKey);
            glAttachShader(id, vs);
            glAttachShader(id, ps);
#ifdef DMC3_GLES
            glProgramParameteri(id, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
#endif
            glLinkProgram(id);
            glDeleteShader(vs);
            glDeleteShader(ps);
            GLint linked = 0;
            glGetProgramiv(id, GL_LINK_STATUS, &linked);
            ok = linked;
            if (!ok)
            {
                char log[4096];
                glGetProgramInfoLog(id, sizeof(log), nullptr, log);
                fprintf(stderr, "[gl] erro ao ligar %016llX + %016llX: %s\n", (unsigned long long)vsKey, (unsigned long long)psKey, log);
            }
            return id;
        }

        // ---- programas prontos em disco (OpenGL ES) ----
        // Compilar um shader no celular leva dezenas de ms e aparece como engasgo na primeira vez que um efeito é usado. O
        // resultado fica gravado (nome = hash do código e do driver) e nas próximas partidas é só carregado.
#ifdef DMC3_GLES
        std::string ProgramFile(const std::string& vsBody, const std::string& psBody)
        {
            static const std::string driver = [] {
                std::string s;
                for (GLenum name : { GL_VENDOR, GL_RENDERER, GL_VERSION })
                    if (const GLubyte* text = glGetString(name))
                        s += reinterpret_cast<const char*>(text);
                return s;
            }();
            uint64_t h = 1469598103934665603ull;
            for (const std::string* s : { &driver, &vsBody, &psBody })
            {
                for (char c : *s)
                    h = (h ^ uint8_t(c)) * 1099511628211ull;
                h = (h ^ 0xFF) * 1099511628211ull;
            }
            char name[32];
            snprintf(name, sizeof(name), "%016llx.bin", (unsigned long long)h);
            return cacheDir + name;
        }

        GLuint LoadProgram(const std::string& path)
        {
            FILE* f = cacheDir.empty() ? nullptr : fopen(path.c_str(), "rb");
            if (!f)
                return 0;
            uint32_t header[2] = {};   // formato e tamanho
            std::vector<uint8_t> data;
            bool ok = fread(header, 4, 2, f) == 2 && header[1] && header[1] < (16u << 20);
            if (ok)
            {
                data.resize(header[1]);
                ok = fread(data.data(), 1, data.size(), f) == data.size();
            }
            fclose(f);
            if (!ok)
                return 0;
            GLuint id = glCreateProgram();
            glProgramBinary(id, header[0], data.data(), GLsizei(data.size()));
            GLint linked = 0;
            glGetProgramiv(id, GL_LINK_STATUS, &linked);
            while (glGetError() != GL_NO_ERROR)   // driver atualizado: recusa o arquivo e compila de novo
                linked = 0;
            if (linked)
                return id;
            glDeleteProgram(id);
            remove(path.c_str());
            return 0;
        }

        void SaveProgram(const std::string& path, GLuint id)
        {
            GLint size = 0, formats = 0;
            glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &formats);
            glGetProgramiv(id, GL_PROGRAM_BINARY_LENGTH, &size);
            if (cacheDir.empty() || formats <= 0 || size <= 0)
                return;
            std::vector<uint8_t> data(static_cast<size_t>(size));
            GLenum format = 0;
            GLsizei written = 0;
            glGetProgramBinary(id, size, &written, &format, data.data());
            if (glGetError() != GL_NO_ERROR || written <= 0)
                return;
            // grava com outro nome e renomeia, para uma gravação interrompida não deixar um arquivo pela metade
            std::string partial = path + ".tmp";
            if (FILE* f = fopen(partial.c_str(), "wb"))
            {
                uint32_t header[2] = { format, uint32_t(written) };
                bool ok = fwrite(header, 4, 2, f) == 2 && fwrite(data.data(), 1, size_t(written), f) == size_t(written);
                ok = fclose(f) == 0 && ok;
                if (!ok || rename(partial.c_str(), path.c_str()) != 0)
                    remove(partial.c_str());
            }
        }
#endif

        // constantes de um shader no programa (na ordem de xenos::Shader::ranges) e o último valor enviado de cada uma. Só o
        // trecho que mudou é enviado (a localização de cada elemento é perguntada ao GL na primeira vez)
        struct Constants
        {
            std::vector<GLint> locations;   // por vec4; -2 = ainda não perguntada
            std::vector<float> sent;
            const char* name = nullptr;
        };

        struct Program
        {
            GLuint id = 0;
            bool ok = false;
            GLint bools = -1, alphaRef = -1, wideScale = -1, blendConstant = -1;
            GLint sizes[32];                 // S<n>
            uint32_t sentSizes[32] = {};
            Constants vs, ps;
            uint64_t constantsFrame = 0;     // quadro e posição das constantes já enviadas
            uint32_t constantsOffset = 0;
            uint32_t sentBools[8] = {};
            float sentAlphaRef = NAN, sentWide = NAN;
            bool boolsSent = false;
        };

        struct ProgramKey
        {
            uint64_t vs, ps;
            uint32_t alpha;
            float wide;       // 0 = wideScale é uniforme
            uint32_t blend;   // 0 = a mistura é do GL; senão RB_BLENDCONTROL (misturado no shader)
            uint32_t mask;    // ... e a máscara de cor
            bool operator==(const ProgramKey&) const = default;
        };
        struct ProgramKeyHash
        {
            size_t operator()(const ProgramKey& k) const { return size_t((k.vs * 0x9E3779B97F4A7C15ull) ^ (k.ps + k.alpha + uint64_t(k.wide * 65536) * 8 + (uint64_t(k.blend) << 8) + k.mask)); }
        };
        std::unordered_map<ProgramKey, Program, ProgramKeyHash>& programs = *new std::unordered_map<ProgramKey, Program, ProgramKeyHash>;

        // Mistura no próprio shader, para as passadas de tela cheia que leem a imagem em que estão desenhando: o resultado vai
        // para outra textura e a antiga é lida (DST), em vez de copiar a imagem inteira antes. Só fatores e operações que o
        // blend do GL também tem; os bits que a máscara não grava ficam com o valor antigo
        constexpr int TargetSlot = 15;   // unidade de textura (o OpenGL ES 3.0 garante 16)

        std::string ShaderBlend(uint32_t control, uint32_t mask)
        {
            auto factor = [](uint32_t f, bool alpha) -> std::string {
                const std::string all = alpha ? ".a" : ".rgb", one = alpha ? "1.0" : "vec3(1.0)";
                auto wrap = [&](const std::string& v) { return alpha ? v : "vec3(" + v + ")"; };
                switch (f)
                {
                case 0: return wrap("0.0");
                case 4: return "src" + all;
                case 5: return "(" + one + " - src" + all + ")";
                case 6: return wrap("src.a");
                case 7: return wrap("1.0 - src.a");
                case 8: return "dst" + all;
                case 9: return "(" + one + " - dst" + all + ")";
                case 10: return wrap("dst.a");
                case 11: return wrap("1.0 - dst.a");
                case 12: return "blendConstant" + all;
                case 13: return "(" + one + " - blendConstant" + all + ")";
                case 14: return wrap("blendConstant.a");
                case 15: return wrap("1.0 - blendConstant.a");
                case 16: return alpha ? "1.0" : "vec3(min(src.a, 1.0 - dst.a))";
                default: return wrap("1.0");
                }
            };
            auto channel = [&](uint32_t c, bool alpha) -> std::string {
                const std::string part = alpha ? ".a" : ".rgb", a = "src" + part, b = "dst" + part;
                const std::string x = a + " * " + factor(c & 0x1F, alpha), y = b + " * " + factor((c >> 8) & 0x1F, alpha);
                switch ((c >> 5) & 7)
                {
                case 1: return x + " - " + y;
                case 2: return "min(" + a + ", " + b + ")";
                case 3: return "max(" + a + ", " + b + ")";
                case 4: return y + " - " + x;
                default: return x + " + " + y;
                }
            };
            std::string code = "    vec4 dst = texelFetch(DST, ivec2(gl_FragCoord.xy), 0), src = clamp(color0, 0.0, 1.0);\n"
                "    color0 = vec4(" + channel(control, false) + ", " + channel(control >> 16, true) + ");\n";
            for (int c = 0; c < 4; c++)
                if (!(mask >> c & 1))
                    code += std::string("    color0.") + "rgba"[c] + " = dst." + "rgba"[c] + ";\n";
            return code;
        }

        // alpha: a função do teste de alfa (0-6), ou 7 sem teste; blend e mask: ver ProgramKey
        Program& GetProgram(const DrawCommand& d, uint32_t alpha, float wide, uint32_t blend = 0, uint32_t mask = 0)
        {
            // os shaders com índice relativo (os ossos dos personagens) usam as 256 constantes, e o OpenGL ES 3.0 só garante
            // 256 uniformes no shader de vértice: neles o wideScale vai escrito no código, senão uma GPU com o mínimo não
            // liga o programa e os personagens somem
            const bool fixedWide = d.vs->relativeConstants;
            Program& p = programs[{ d.vsKey, d.psKey, alpha, fixedWide ? wide : 0.0f, blend, mask }];
            if (p.id)
                return p;
            uint64_t start = platform::NowNs();
            std::string vs = d.vs->body;
            const std::string declaration = "uniform float wideScale;";
            if (size_t at = vs.find(declaration); fixedWide && at != std::string::npos)
            {
                char value[64];
                snprintf(value, sizeof(value), "const float wideScale = %.7f;", wide);
                vs.replace(at, declaration.size(), value);
            }
            std::string ps = d.ps->body;
            if (alpha != 7)
                ps = "#define ALPHA_FUNC " + std::to_string(alpha) + "\n" + ps;
            if (blend)
            {
                ps.insert(ps.rfind('}'), ShaderBlend(blend, mask));
                ps = "uniform sampler2D DST;\nuniform vec4 blendConstant;\n" + ps;
            }
            // DMC3_FLAT_PS=1: pinta tudo de vermelho (diagnóstico de geometria)
            static const bool flat = getenv("DMC3_FLAT_PS") != nullptr;
            size_t tail = ps.find("#ifdef ALPHA_FUNC\n    bool");
            if (flat && tail != std::string::npos)
                ps.insert(tail, "    color0 = vec4(1.0, 0.0, 0.0, 1.0);\n");
            bool cached = false;
#ifdef DMC3_GLES
            std::string path = ProgramFile(vs, ps);
            p.id = LoadProgram(path);
            cached = p.ok = p.id != 0;
            if (!p.id)
            {
                p.id = Link(vs, ps, d.vsKey, d.psKey, p.ok);
                if (p.ok)
                    SaveProgram(path, p.id);
            }
#else
            p.id = Link(vs, ps, d.vsKey, d.psKey, p.ok);
#endif
            if (!p.ok)
                return p;
            uint64_t took = (platform::NowNs() - start) / 1000000;
            if (took > 20)
                fprintf(stderr, "[gl] programa %016llX + %016llX %s em %llu ms\n", (unsigned long long)d.vsKey,
                    (unsigned long long)d.psKey, cached ? "carregado" : "compilado", (unsigned long long)took);
            glUseProgram(p.id);
            p.bools = glGetUniformLocation(p.id, "B");
            p.alphaRef = glGetUniformLocation(p.id, "alphaRef");
            p.wideScale = glGetUniformLocation(p.id, "wideScale");
            p.blendConstant = glGetUniformLocation(p.id, "blendConstant");
            if (GLint target = glGetUniformLocation(p.id, "DST"); target >= 0)
                glUniform1i(target, TargetSlot);
            p.vs.name = "VC";
            p.ps.name = "PC";
            for (auto [c, shader] : { std::pair{ &p.vs, d.vs }, std::pair{ &p.ps, d.ps } })
            {
                c->locations.assign(shader->constantCount, -2);
                c->sent.assign(size_t(shader->constantCount) * 4, NAN);
            }
            for (int i = 0; i < 32; i++)
            {
                p.sizes[i] = -1;
                if (!(d.ps->textureMask >> i & 1))
                    continue;
                GLint location = glGetUniformLocation(p.id, ("T" + std::to_string(i)).c_str());
                if (location >= 0)
                    glUniform1i(location, i);
                if (d.ps->sizeMask >> i & 1)
                    p.sizes[i] = glGetUniformLocation(p.id, ("S" + std::to_string(i)).c_str());
            }
            return p;
        }

        // values: as constantes do shader em sequência, como em Frame::constants
        void SendConstants(GLuint program, Constants& c, const float* values)
        {
            float* sent = c.sent.data();
            uint32_t first = 0, last = uint32_t(c.locations.size());
            while (first < last && memcmp(values + first * 4, sent + first * 4, 16) == 0)
                first++;
            while (last > first && memcmp(values + last * 4 - 4, sent + last * 4 - 4, 16) == 0)
                last--;
            if (first == last)
                return;
            GLint& location = c.locations[first];
            if (location == -2)
            {
                char name[16];
                snprintf(name, sizeof(name), "%s[%u]", c.name, first);
                location = glGetUniformLocation(program, name);
            }
            if (location >= 0)   // senão, o compilador cortou o fim do vetor (constantes que não usa)
                glUniform4fv(location, GLsizei(last - first), values + size_t(first) * 4);
            memcpy(sent + first * 4, values + first * 4, size_t(last - first) * 16);
        }

        // fator de blend da Xenos -> OpenGL
        GLenum BlendFactor(uint32_t f)
        {
            switch (f)
            {
            case 0: return GL_ZERO;
            case 1: return GL_ONE;
            case 4: return GL_SRC_COLOR;
            case 5: return GL_ONE_MINUS_SRC_COLOR;
            case 6: return GL_SRC_ALPHA;
            case 7: return GL_ONE_MINUS_SRC_ALPHA;
            case 8: return GL_DST_COLOR;
            case 9: return GL_ONE_MINUS_DST_COLOR;
            case 10: return GL_DST_ALPHA;
            case 11: return GL_ONE_MINUS_DST_ALPHA;
            case 12: return GL_CONSTANT_COLOR;
            case 13: return GL_ONE_MINUS_CONSTANT_COLOR;
            case 14: return GL_CONSTANT_ALPHA;
            case 15: return GL_ONE_MINUS_CONSTANT_ALPHA;
            case 16: return GL_SRC_ALPHA_SATURATE;
            default: return GL_ONE;
            }
        }

        GLenum BlendOp(uint32_t op)
        {
            switch (op)
            {
            case 1: return GL_FUNC_SUBTRACT;
            case 2: return GL_MIN;
            case 3: return GL_MAX;
            case 4: return GL_FUNC_REVERSE_SUBTRACT;
            default: return GL_FUNC_ADD;
            }
        }

        GLenum StencilOp(uint32_t op)
        {
            static const GLenum Ops[] = { GL_KEEP, GL_ZERO, GL_REPLACE, GL_INCR, GL_DECR, GL_INVERT, GL_INCR_WRAP, GL_DECR_WRAP };
            return Ops[op & 7];
        }

        GLenum CompareFunc(uint32_t f)
        {
            static const GLenum Funcs[] = { GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS };
            return Funcs[f & 7];
        }

        // ---- imagens ----
        // Cada superfície do jogo (render target de cor ou de profundidade) é uma textura, no tamanho dela vezes a escala de
        // resolução. O Resolve do console copia a superfície da EDRAM para uma textura na memória; aqui a cópia fica para
        // depois: a imagem resolvida aponta para a textura da superfície e só vira uma cópia se a superfície for alterada
        // enquanto a imagem ainda é necessária. Com o quadro inteiro na lista dá para saber se ela será lida de novo:
        //   - a próxima coisa que acontece com a imagem é outro Resolve por cima: não copia nada;
        //   - a superfície vai ser apagada ou coberta por inteiro: a imagem fica com a textura e a superfície ganha outra.
        // Nas GPUs de celular cada cópia custa um passe inteiro (guardar e recarregar a imagem na memória).
        struct Surface;
        struct Image
        {
            uint32_t address = 0, width = 0, height = 0;
            bool depth = false, valid = false;
            Surface* source = nullptr;        // ainda na textura da superfície
            GLuint texture = 0;               // própria (0 = nenhuma)
            uint32_t textureWidth = 0, textureHeight = 0;
            bool textureDepth = false;
            bool alphaKnown = false;          // como em Surface
            float alpha = 0;
        };
        struct Surface
        {
            bool depth = false;
            GLuint texture = 0;
            uint32_t width = 0, height = 0;           // da textura (sem a escala)
            uint32_t fullWidth = 0, fullHeight = 0;   // da superfície no console
            // a altura no console é arredondada para blocos da EDRAM (640x368 para uma imagem de 640x360): se todos os
            // Resolves usam só este pedaço, a textura fica do tamanho dele e dispensa a cópia
            uint32_t cropWidth = 0, cropHeight = 0;
            bool neverCrop = false;
            // alfa igual na imagem inteira: as passadas de tela cheia que só gravam a cor (quase todas as do bloom) podem
            // começar numa textura nova, apagada com este alfa, em vez de guardar a antiga
            bool alphaKnown = false;
            float alpha = 0;
            bool stencilKnown = false;                // stencil igual na imagem inteira (nenhum desenho gravou depois do Clear)
            uint32_t stencil = 0;
            std::vector<Image*> images;               // resolvidas que ainda apontam para cá
        };
        std::unordered_map<uint32_t, Surface>& colorSurfaces = *new std::unordered_map<uint32_t, Surface>;
        // a profundidade de um mesmo objeto pode aparecer com tamanhos diferentes
        std::map<std::pair<uint32_t, uint64_t>, Surface>& depthSurfaces = *new std::map<std::pair<uint32_t, uint64_t>, Surface>;
        std::unordered_map<uint32_t, Image>& images = *new std::unordered_map<uint32_t, Image>;   // endereço -> resolvida
        std::map<std::pair<GLuint, GLuint>, GLuint>& framebuffers = *new std::map<std::pair<GLuint, GLuint>, GLuint>;   // (cor, profundidade)

        float scale = 1;
        GLsizei Scaled(uint32_t v) { return std::max<GLsizei>(1, GLsizei(std::lround(float(v) * scale))); }

        // texturas de superfícies e imagens sem uso no momento
        struct FreeTexture
        {
            GLuint id;
            uint32_t width, height;
            bool depth;
        };
        std::vector<FreeTexture>& freeTextures = *new std::vector<FreeTexture>;
        // uma textura pode servir a mais de uma imagem (Resolves seguidos da mesma superfície): donos além do primeiro
        std::unordered_map<GLuint, uint32_t>& sharedTextures = *new std::unordered_map<GLuint, uint32_t>;

        // ---- estado do GL já aplicado: só chama o driver quando muda ----
        bool stateKnown = false;
        GLuint boundFramebuffer = 0, boundColor = 0, boundDepth = 0, boundProgram = 0;
        RenderState lastState;
        uint32_t lastTargetWidth = 0, lastTargetHeight = 0;
        bool lastDepth = false;
        GLuint boundTextures[32] = {}, boundSamplers[32] = {};
        Attribute boundAttributes[16];
        bool attributeKnown[16] = {}, attributeEnabled[16] = {};
        GLuint boundIndices = 0;
        uint32_t restartBytes = 0;

        // os desenhos por cima (controles, aviso de estilo) e as cópias mexem no estado por conta própria
        void ForgetState()
        {
            stateKnown = false;
            boundFramebuffer = boundColor = boundDepth = boundProgram = 0;
            memset(boundTextures, 0, sizeof(boundTextures));
            memset(boundSamplers, 0xFF, sizeof(boundSamplers));
            memset(attributeKnown, 0, sizeof(attributeKnown));
        }

        // GL_TEXTURE_2D da unidade 0, para criar e enviar texturas
        void BindForUpload(GLuint id)
        {
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, id);
            boundTextures[0] = id;
        }

        GLuint NewTexture(GLenum filter)
        {
            GLuint id;
            glGenTextures(1, &id);
            BindForUpload(id);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            return id;
        }

        GLuint Framebuffer(GLuint color, GLuint depth)
        {
            GLuint& fbo = framebuffers[{ color, depth }];
            if (fbo)
                return fbo;
            glGenFramebuffers(1, &fbo);
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            boundFramebuffer = boundColor = boundDepth = 0;
            if (color)
            {
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
            }
            else
            {
                GLenum none = GL_NONE;
                glDrawBuffers(1, &none);
                glReadBuffer(GL_NONE);
            }
            if (depth)
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, GL_TEXTURE_2D, depth, 0);
            GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
            if (status != GL_FRAMEBUFFER_COMPLETE)
                fprintf(stderr, "[gl] framebuffer incompleto (%X) para %u/%u\n", status, color, depth);
            return fbo;
        }

        // Estimativa do que uma GPU de celular lê e grava nos alvos: cada passada lê a cor e a profundidade no começo (menos o
        // que é apagado ou descartado) e grava as duas no fim; uma cópia lê e grava. 4 bytes por pixel
        std::unordered_map<GLuint, uint32_t>& textureBytes = *new std::unordered_map<GLuint, uint32_t>;
        bool loadColor = false, loadDepth = false;   // passada recém-começada: conteúdo antigo ainda não usado nem descartado

        void CountLoads()
        {
            stats.traffic += (loadColor && boundColor ? textureBytes[boundColor] : 0) + (loadDepth && boundDepth ? textureBytes[boundDepth] : 0);
            loadColor = loadDepth = false;
        }

        // true se trocou de framebuffer
        bool BindTarget(GLuint color, GLuint depth)
        {
            GLuint fbo = Framebuffer(color, depth);
            if (fbo == boundFramebuffer)
                return false;
            stats.traffic += (color ? textureBytes[color] : 0) + (depth ? textureBytes[depth] : 0);
            loadColor = loadDepth = true;
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            boundFramebuffer = fbo;
            boundColor = color;
            boundDepth = depth;
            stats.passes++;
            return true;
        }

        GLuint AcquireTexture(uint32_t width, uint32_t height, bool depth)
        {
            for (size_t i = 0; i < freeTextures.size(); i++)
                if (freeTextures[i].width == width && freeTextures[i].height == height && freeTextures[i].depth == depth)
                {
                    GLuint id = freeTextures[i].id;
                    freeTextures.erase(freeTextures.begin() + long(i));
                    return id;
                }
            GLuint id = NewTexture(depth ? GL_NEAREST : GL_LINEAR);
            textureBytes[id] = uint32_t(Scaled(width) * Scaled(height) * 4);
            if (depth)
                glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH24_STENCIL8, Scaled(width), Scaled(height), 0, GL_DEPTH_STENCIL,
                    GL_UNSIGNED_INT_24_8, nullptr);
            else
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, Scaled(width), Scaled(height), 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            return id;
        }

        void ReleaseTexture(GLuint id, uint32_t width, uint32_t height, bool depth)
        {
            if (!id)
                return;
            if (auto it = sharedTextures.find(id); it != sharedTextures.end())
            {
                if (--it->second == 0)
                    sharedTextures.erase(it);
                return;
            }
            freeTextures.push_back({ id, width, height, depth });
        }

        void DeleteTexture(GLuint id)
        {
            for (auto it = framebuffers.begin(); it != framebuffers.end();)
                if (it->first.first == id || it->first.second == id)
                {
                    glDeleteFramebuffers(1, &it->second);
                    it = framebuffers.erase(it);
                }
                else
                {
                    ++it;
                }
            glDeleteTextures(1, &id);
            ForgetState();
        }

        // copia os primeiros width x height (sem a escala); de tamanhos em pixels diferentes quando a escala muda
        void Blit(GLuint from, GLuint to, bool depth, GLsizei fromW, GLsizei fromH, GLsizei toW, GLsizei toH)
        {
            GLuint read = depth ? Framebuffer(0, from) : Framebuffer(from, 0);
            GLuint draw = depth ? Framebuffer(0, to) : Framebuffer(to, 0);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, draw);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_TRUE);
            glStencilMask(0xFF);
            stateKnown = false;
            boundFramebuffer = boundColor = boundDepth = 0;
            bool same = fromW == toW && fromH == toH;
            stats.traffic += uint64_t(fromW * fromH + toW * toH) * 4;
            glBlitFramebuffer(0, 0, fromW, fromH, 0, 0, toW, toH, depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT,
                depth || same ? GL_NEAREST : GL_LINEAR);
        }

        bool detailed = false;   // quadro com diagnóstico (Frame::detailed)

        void Copy(GLuint from, GLuint to, bool depth, uint32_t width, uint32_t height, uint32_t address = 0, uint32_t position = 0)
        {
            if (detailed)
                fprintf(stderr, "[debug]   cópia de %s %ux%u da imagem %08X no comando %u\n", depth ? "profundidade" : "cor", width, height,
                    address, position);
            Blit(from, to, depth, Scaled(width), Scaled(height), Scaled(width), Scaled(height));
            stats.copies++;
        }

        // ---- o que ainda vai acontecer com cada imagem resolvida neste quadro ----
        struct Event
        {
            uint32_t position;
            bool read;
        };
        std::unordered_map<uint32_t, std::vector<Event>>& events = *new std::unordered_map<uint32_t, std::vector<Event>>;

        void BuildEvents(const Frame& f)
        {
            for (auto& [address, list] : events)
                list.clear();
            for (uint32_t i = 0; i < f.commands.size(); i++)
            {
                const Command& c = f.commands[i];
                if (c.type == Command::Draw)
                {
                    const DrawCommand& d = f.draws[c.index];
                    for (uint32_t k = 0; k < d.textureCount; k++)
                        if (uint32_t address = f.bindings[d.textures + k].address)
                            events[address].push_back({ i, true });
                }
                else if (c.type == Command::Resolve)
                {
                    // um Resolve menor que a imagem não apaga o resto dela
                    const ResolveCommand& r = f.resolves[c.index];
                    uint32_t w = r.depth && r.target.depthWidth ? r.target.depthWidth : r.target.width;
                    uint32_t h = r.depth && r.target.depthHeight ? r.target.depthHeight : r.target.height;
                    events[r.address].push_back({ i, w < r.width || h < r.height });
                }
            }
            if (f.frontBuffer)
                events[f.frontBuffer].push_back({ uint32_t(f.commands.size()), true });
        }

        // da posição em diante, a imagem é sobrescrita antes de alguém ler?
        bool WillBeOverwritten(uint32_t address, uint32_t position)
        {
            auto it = events.find(address);
            if (it == events.end())
                return false;
            for (const Event& e : it->second)
                if (e.position >= position)
                    return !e.read;
            return false;
        }

        // garante uma textura própria do tamanho da imagem
        void OwnTexture(Image& im)
        {
            if (im.texture && im.textureWidth == im.width && im.textureHeight == im.height && im.textureDepth == im.depth &&
                !sharedTextures.count(im.texture))
                return;
            ReleaseTexture(im.texture, im.textureWidth, im.textureHeight, im.textureDepth);
            im.texture = AcquireTexture(im.width, im.height, im.depth);
            im.textureWidth = im.width;
            im.textureHeight = im.height;
            im.textureDepth = im.depth;
        }

        // a imagem deixa de apontar para a superfície, com uma cópia do conteúdo
        void Materialize(Image& im)
        {
            Surface* s = im.source;
            if (!s)
                return;
            im.source = nullptr;
            im.alphaKnown = s->alphaKnown;
            im.alpha = s->alpha;
            s->images.erase(std::find(s->images.begin(), s->images.end(), &im));
            OwnTexture(im);
            Copy(s->texture, im.texture, im.depth, im.width, im.height, im.address, ~0u);
        }

        void Detach(Image& im)
        {
            if (!im.source)
                return;
            std::vector<Image*>& list = im.source->images;
            list.erase(std::find(list.begin(), list.end(), &im));
            im.source = nullptr;
        }

        void Resize(Surface& s, uint32_t width, uint32_t height, bool keep)
        {
            GLuint texture = AcquireTexture(width, height, s.depth);
            if (keep && s.texture)
                Copy(s.texture, texture, s.depth, std::min(width, s.width), std::min(height, s.height));
            ReleaseTexture(s.texture, s.width, s.height, s.depth);
            s.texture = texture;
            s.width = width;
            s.height = height;
        }

        // antes de qualquer comando que altere a superfície; overwrite = o conteúdo atual dela não será mais usado
        void BeginWrite(Surface& s, uint32_t position, bool overwrite)
        {
            GLuint kept = 0;   // a textura atual ficou com uma imagem
            for (Image* im : s.images)
            {
                im->source = nullptr;
                im->alphaKnown = s.alphaKnown;
                im->alpha = s.alpha;
                if (WillBeOverwritten(im->address, position))
                {
                    im->valid = false;
                    stats.copiesAvoided++;
                    continue;
                }
                if (overwrite && im->width == s.width && im->height == s.height)
                {
                    ReleaseTexture(im->texture, im->textureWidth, im->textureHeight, im->textureDepth);
                    if (kept)
                        sharedTextures[kept]++;
                    im->texture = kept = s.texture;
                    im->textureWidth = s.width;
                    im->textureHeight = s.height;
                    im->textureDepth = s.depth;
                    stats.copiesAvoided++;
                    continue;
                }
                OwnTexture(*im);
                Copy(s.texture, im->texture, im->depth, im->width, im->height, im->address, position);
            }
            s.images.clear();
            if (!overwrite)
                return;
            bool crop = s.cropWidth && !s.neverCrop;
            uint32_t width = crop ? s.cropWidth : s.fullWidth, height = crop ? s.cropHeight : s.fullHeight;
            if (kept)
            {
                s.texture = AcquireTexture(width, height, s.depth);
                s.width = width;
                s.height = height;
            }
            else if (width != s.width || height != s.height)
            {
                Resize(s, width, height, false);
            }
        }

        // um desenho ou Resolve usa além do pedaço guardado: volta ao tamanho inteiro
        void Uncrop(Surface& s, uint32_t position)
        {
            if (s.width == s.fullWidth && s.height == s.fullHeight)
                return;
            s.neverCrop = true;
            BeginWrite(s, position, false);
            Resize(s, s.fullWidth, s.fullHeight, true);
        }

        void ClearTexture(GLuint texture, bool depth)
        {
            BindTarget(depth ? 0 : texture, depth ? texture : 0);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_TRUE);
            glStencilMask(0xFF);
            stateKnown = false;
            glClearColor(0, 0, 0, 0);
            glClearDepthf(1);
            glClearStencil(0);
            glClear(depth ? GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT : GL_COLOR_BUFFER_BIT);
            loadColor = loadDepth = false;
        }

        Surface* GetSurface(const Target& t, bool depth, uint32_t position)
        {
            if (depth ? !t.depth : !t.color)
                return nullptr;
            // a profundidade tem o tamanho da própria superfície, para ser a mesma com ou sem render target de cor
            uint32_t width = depth && t.depthWidth ? t.depthWidth : t.width, height = depth && t.depthHeight ? t.depthHeight : t.height;
            Surface& s = depth ? depthSurfaces[{ t.depth, (uint64_t(width) << 32) | height }] : colorSurfaces[t.color];
            if (!s.texture || s.fullWidth != width || s.fullHeight != height)
            {
                if (s.texture)
                    BeginWrite(s, position, false);
                s.depth = depth;
                s.fullWidth = width;
                s.fullHeight = height;
                s.cropWidth = s.cropHeight = 0;
                s.neverCrop = false;
                Resize(s, width, height, false);
                ClearTexture(s.texture, depth);
                s.alphaKnown = s.stencilKnown = true;
                s.alpha = 0;
                s.stencil = 0;
            }
            return &s;
        }

        // muda a escala de resolução: as imagens que já existem são ampliadas ou reduzidas
        void Rescale(float next)
        {
            fprintf(stderr, "[gl] escala de resolução: %.0f%%\n", next * 100);
            float old = scale;
            std::unordered_map<GLuint, GLuint> shared;   // as divididas entre imagens são convertidas uma vez
            auto convert = [&](GLuint& texture, uint32_t width, uint32_t height, bool depth) {
                if (!texture)
                    return;
                if (auto it = shared.find(texture); it != shared.end())
                {
                    texture = it->second;
                    return;
                }
                auto owners = sharedTextures.extract(texture);
                scale = old;
                GLsizei fromW = Scaled(width), fromH = Scaled(height);
                scale = next;
                GLuint fresh = AcquireTexture(width, height, depth);
                Blit(texture, fresh, depth, fromW, fromH, Scaled(width), Scaled(height));
                if (!owners.empty())
                {
                    shared[texture] = fresh;
                    owners.key() = fresh;
                    sharedTextures.insert(std::move(owners));
                }
                DeleteTexture(texture);
                texture = fresh;
            };
            std::vector<FreeTexture> unused;
            unused.swap(freeTextures);
            for (FreeTexture& t : unused)
                DeleteTexture(t.id);
            for (auto& [address, s] : colorSurfaces)
                convert(s.texture, s.width, s.height, false);
            for (auto& [key, s] : depthSurfaces)
                convert(s.texture, s.width, s.height, true);
            for (auto& [address, im] : images)
                convert(im.texture, im.textureWidth, im.textureHeight, im.textureDepth);
            scale = next;
            ForgetState();
        }

        // ---- buffers e texturas enviados pela thread do jogo ----
        std::vector<GLuint>& buffers = *new std::vector<GLuint>;    // número (Frame::buffers) -> buffer do GL
        std::vector<GLuint>& textures = *new std::vector<GLuint>;
        // dados do quadro: um buffer por quadro, em rodízio, sempre com glBufferData (o driver troca o armazenamento sem
        // esperar a GPU; escrever por partes num buffer em uso faz o driver do Mali copiar o buffer inteiro)
        constexpr int FrameBuffers = 4;
        GLuint frameVertices[FrameBuffers] = {}, frameIndices[FrameBuffers] = {};
        int frameBuffer = 0;

        GLuint& At(std::vector<GLuint>& list, uint32_t handle)
        {
            if (list.size() <= handle)
                list.resize(handle + 64, 0);
            return list[handle];
        }

        void BindIndexBuffer(GLuint id)
        {
            if (boundIndices != id)
                glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, id);
            boundIndices = id;
        }

        void Upload(const Frame& f)
        {
            glBindVertexArray(vao);
            for (size_t i = 0; i < f.textureCount; i++)
            {
                const TextureUpload& t = f.textures[i];
                GLuint& id = At(textures, t.handle);
                if (id)
                    BindForUpload(id);
                else
                    id = NewTexture(GL_LINEAR);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(t.width), GLsizei(t.height), 0, GL_RGBA, GL_UNSIGNED_BYTE, t.pixels.data());
                // mipmaps gerados a partir do nível 0 (os níveis do console ficam no endereço de mip, ainda não lido)
                glGenerateMipmap(GL_TEXTURE_2D);
                stats.uploadBytes += t.pixels.size() * 4;
            }
            for (const BufferUpload& b : f.buffers)
            {
                GLuint& id = At(buffers, b.handle);
                if (!id)
                    glGenBuffers(1, &id);
                if (b.index)
                    BindIndexBuffer(id);
                else
                    glBindBuffer(GL_ARRAY_BUFFER, id);
                glBufferData(b.index ? GL_ELEMENT_ARRAY_BUFFER : GL_ARRAY_BUFFER, b.size, f.bufferData.data() + b.offset, GL_STATIC_DRAW);
                stats.uploadBytes += b.size;
            }
            frameBuffer = (frameBuffer + 1) % FrameBuffers;
            if (!f.vertices.empty())
            {
                glBindBuffer(GL_ARRAY_BUFFER, frameVertices[frameBuffer]);
                glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(f.vertices.size()), f.vertices.data(), GL_STREAM_DRAW);
            }
            if (!f.indices.empty())
            {
                BindIndexBuffer(frameIndices[frameBuffer]);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(f.indices.size()), f.indices.data(), GL_STREAM_DRAW);
            }
            stats.uploadBytes += f.vertices.size() + f.indices.size();
            // os números dos buffers do quadro e os liberados podem repetir com outro conteúdo
            memset(attributeKnown, 0, sizeof(attributeKnown));
        }

        // ---- amostradores (sampler objects) por estado do fetch constant ----
        std::unordered_map<uint32_t, GLuint>& samplers = *new std::unordered_map<uint32_t, GLuint>;

        GLenum WrapMode(uint8_t clamp)
        {
            switch (clamp)
            {
            case 0: return GL_REPEAT;
            case 1: return GL_MIRRORED_REPEAT;
            default: return GL_CLAMP_TO_EDGE;   // as variantes de clamp/espelho único da Xenos
            }
        }

        // depth: textura de profundidade resolvida (o OpenGL ES só amostra profundidade com filtro "ponto")
        GLuint Sampler(const TextureBinding& t, bool hasMips, bool depth)
        {
            uint32_t key = t.clampX | (t.clampY << 3) | (t.magFilter << 6) | (t.minFilter << 8) | (t.mipFilter << 10) |
                (uint32_t(hasMips) << 12) | (uint32_t(depth) << 13);
            GLuint& id = samplers[key];
            if (id)
                return id;
            glGenSamplers(1, &id);
            glSamplerParameteri(id, GL_TEXTURE_WRAP_S, WrapMode(t.clampX));
            glSamplerParameteri(id, GL_TEXTURE_WRAP_T, WrapMode(t.clampY));
            glSamplerParameteri(id, GL_TEXTURE_MAG_FILTER, t.magFilter == 0 ? GL_NEAREST : GL_LINEAR);
            bool linear = t.minFilter != 0;
            GLenum min = linear ? GL_LINEAR : GL_NEAREST;
            if (hasMips && t.mipFilter == 0)
                min = linear ? GL_LINEAR_MIPMAP_NEAREST : GL_NEAREST_MIPMAP_NEAREST;
            else if (hasMips && t.mipFilter == 1)
                min = linear ? GL_LINEAR_MIPMAP_LINEAR : GL_NEAREST_MIPMAP_LINEAR;
            if (depth)
            {
                glSamplerParameteri(id, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
                min = GL_NEAREST;
            }
            glSamplerParameteri(id, GL_TEXTURE_MIN_FILTER, min);
            return id;
        }

        // ---- capturas ("RGBA" + largura + altura (u32 LE) + linhas de baixo para cima) ----
        void SavePixels(const char* path, GLuint fbo, int w, int h, bool topFirst)
        {
            std::vector<uint8_t> pixels(size_t(w) * h * 4);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
            boundFramebuffer = 0;
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            if (topFirst)   // as imagens do console têm a linha 0 em cima
                for (int y = 0; y < h / 2; y++)
                    std::swap_ranges(pixels.begin() + size_t(y) * w * 4, pixels.begin() + size_t(y + 1) * w * 4,
                        pixels.begin() + size_t(h - 1 - y) * w * 4);
            if (FILE* f = fopen(path, "wb"))
            {
                fwrite("RGBA", 1, 4, f);
                fwrite(&w, 4, 1, f);
                fwrite(&h, 4, 1, f);
                fwrite(pixels.data(), 1, pixels.size(), f);
                fclose(f);
                fprintf(stderr, "[gl] captura em %s\n", path);
            }
        }

        // ---- comandos ----
        void ApplyState(const RenderState& s, const Target& t, bool depth)
        {
            if (stateKnown && s == lastState && t.width == lastTargetWidth && t.height == lastTargetHeight && depth == lastDepth)
                return;
            // só o que mudou em relação ao último estado aplicado
            bool all = !stateKnown;
            const RenderState& o = lastState;
            if (all || !(s.blend == o.blend))
            {
                const BlendState& blend = s.blend;
                if (all || blend.enable != o.blend.enable)
                    blend.enable ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
                if (blend.enable)
                {
                    uint32_t c = blend.control;
                    uint32_t a = blend.separateAlpha ? c >> 16 : c;
                    glBlendFuncSeparate(BlendFactor(c & 0x1F), BlendFactor((c >> 8) & 0x1F), BlendFactor(a & 0x1F), BlendFactor((a >> 8) & 0x1F));
                    glBlendEquationSeparate(BlendOp((c >> 5) & 7), BlendOp((a >> 5) & 7));
                    glBlendColor(blend.constant[0], blend.constant[1], blend.constant[2], blend.constant[3]);
                }
            }
            if (all || s.depthTest != o.depthTest || s.depthWrite != o.depthWrite || s.depthFunc != o.depthFunc || depth != lastDepth)
            {
                static const bool noDepth = getenv("DMC3_NO_DEPTH") != nullptr;
                if (s.depthTest && depth && !noDepth)
                {
                    glEnable(GL_DEPTH_TEST);
                    glDepthFunc(CompareFunc(s.depthFunc));
                }
                else
                {
                    glDisable(GL_DEPTH_TEST);
                }
                glDepthMask(s.depthWrite && depth ? GL_TRUE : GL_FALSE);
            }
            if (all || s.colorMask != o.colorMask)
                glColorMask(s.colorMask & 1, (s.colorMask >> 1) & 1, (s.colorMask >> 2) & 1, (s.colorMask >> 3) & 1);
            // com o y invertido, o sentido dos triângulos na tela também inverte (vale para o culling e para o stencil
            // de frente e verso)
            if (all || s.frontIsCW != o.frontIsCW)
                glFrontFace(s.frontIsCW ? GL_CCW : GL_CW);
            if (all || !(s.stencil == o.stencil) || depth != lastDepth)
            {
                if (s.stencil.enable && depth)
                {
                    glEnable(GL_STENCIL_TEST);
                    for (int side = 0; side < 2; side++)
                    {
                        GLenum face = side ? GL_BACK : GL_FRONT;
                        glStencilFuncSeparate(face, CompareFunc(s.stencil.func[side]), s.stencil.ref[side], s.stencil.mask[side]);
                        glStencilOpSeparate(face, StencilOp(s.stencil.fail[side]), StencilOp(s.stencil.depthFail[side]),
                            StencilOp(s.stencil.pass[side]));
                        glStencilMaskSeparate(face, s.stencil.writeMask[side]);
                    }
                }
                else
                {
                    glDisable(GL_STENCIL_TEST);
                }
            }
            if (all || s.cullFront != o.cullFront || s.cullBack != o.cullBack)
            {
                if (s.cullFront || s.cullBack)
                {
                    glEnable(GL_CULL_FACE);
                    glCullFace(s.cullFront && s.cullBack ? GL_FRONT_AND_BACK : s.cullFront ? GL_FRONT : GL_BACK);
                }
                else
                {
                    glDisable(GL_CULL_FACE);
                }
            }
            if (all || s.viewport != o.viewport || s.viewportX != o.viewportX || s.viewportY != o.viewportY || s.viewportW != o.viewportW ||
                s.viewportH != o.viewportH || s.depthMin != o.depthMin || s.depthMax != o.depthMax || t.width != lastTargetWidth ||
                t.height != lastTargetHeight)
            {
                if (s.viewport && s.viewportW > 0 && s.viewportH > 0)
                {
                    if (scale == 1)
                    {
                        glViewport(GLint(s.viewportX), GLint(s.viewportY), GLsizei(s.viewportW), GLsizei(s.viewportH));
                    }
                    else
                    {
                        auto edge = [](float v) { return GLint(std::lround(v * scale)); };
                        GLint x = edge(s.viewportX), y = edge(s.viewportY);
                        glViewport(x, y, std::max(1, edge(s.viewportX + s.viewportW) - x), std::max(1, edge(s.viewportY + s.viewportH) - y));
                    }
                    glDepthRangef(s.depthMin, s.depthMax);
                }
                else
                {
                    glViewport(0, 0, Scaled(t.width), Scaled(t.height));
                    glDepthRangef(0, 1);
                }
            }
            stateKnown = true;
            lastState = s;
            lastTargetWidth = t.width;
            lastTargetHeight = t.height;
            lastDepth = depth;
        }

        bool UsesDepth(const DrawCommand& d)
        {
            // um teste que sempre passa e não grava nada (as passadas de tela cheia do jogo) não precisa da profundidade, que
            // uma GPU de celular leria e gravaria de volta na memória
            const RenderState& s = d.state;
            return d.target.depth && ((s.depthTest && (s.depthWrite || s.depthFunc != 7)) || s.stencil.enable);
        }

        // por comando: a passada (desenhos seguidos no mesmo alvo) ainda usa a profundidade deste ponto em diante? Sem isso
        // ela nem é ligada ao framebuffer, e as GPUs de celular não a recarregam nas passadas de tela cheia
        std::vector<uint8_t>& passDepth = *new std::vector<uint8_t>;
        // ... e a primeira coisa que ela faz com a profundidade é apagar? Então o comando (+1) deste Clear
        std::vector<uint32_t>& passDepthClear = *new std::vector<uint32_t>;

        void BuildPasses(const Frame& f)
        {
            passDepth.assign(f.commands.size(), 0);
            passDepthClear.assign(f.commands.size(), 0);
            bool uses = false;
            uint32_t clear = 0;
            const Target* target = nullptr;
            for (size_t i = f.commands.size(); i-- > 0;)
            {
                const Command& c = f.commands[i];
                if (c.type == Command::Resolve)
                {
                    target = nullptr;
                    continue;
                }
                const Target& t = c.type == Command::Draw ? f.draws[c.index].target : f.clears[c.index].target;
                if (!target || !(*target == t))
                {
                    uses = false;
                    clear = 0;
                }
                target = &t;
                bool here = c.type == Command::Draw ? UsesDepth(f.draws[c.index]) : t.depth && (f.clears[c.index].flags & 0x30);
                if (here)
                    clear = c.type == Command::Clear && (f.clears[c.index].flags & 0x10) ? uint32_t(i) + 1 : 0;
                uses |= here;
                passDepth[i] = uses;
                passDepthClear[i] = clear;
            }
        }

        // Começo de uma passada que cobre a superfície inteira: o conteúdo antigo não interessa, e as GPUs de celular nem
        // precisam recarregá-lo da memória. keepAlpha: ela não grava o alfa, que é o mesmo na imagem toda.
        // DMC3_TEST_OVERWRITE=1 (teste): pinta de rosa o que é considerado descartável; se aparecer na tela, a conclusão
        // estava errada
        void Discard(bool rebound, bool keepAlpha, float alpha)
        {
            static const bool test = getenv("DMC3_TEST_OVERWRITE") != nullptr;
            loadColor = false;
            if (keepAlpha || test)
            {
                glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                stateKnown = false;
                glClearColor(test ? 1 : 0, 0, test ? 1 : 0, keepAlpha ? alpha : 1);
                glClear(GL_COLOR_BUFFER_BIT);
                return;
            }
#ifdef DMC3_GLES
            if (rebound)
            {
                GLenum attachment = GL_COLOR_ATTACHMENT0;
                glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &attachment);
            }
#else
            (void)rebound;
#endif
        }

        // Prepara o Clear da profundidade e do stencil e devolve o que apagar. Se só a profundidade é apagada mas o stencil tem o
        // mesmo valor na imagem inteira, apaga os dois: assim o conteúdo antigo não precisa ser lido da memória
        GLbitfield ClearDepth(Surface& depth, const ClearCommand& c, uint32_t position)
        {
            if (c.flags & 0x20)
            {
                depth.stencilKnown = true;
                depth.stencil = c.stencil & 0xFF;
            }
            bool all = (c.flags & 0x10) && depth.stencilKnown;
            BeginWrite(depth, position, all);
            return (c.flags & 0x10 ? GL_DEPTH_BUFFER_BIT : 0) | (all || (c.flags & 0x20) ? GL_STENCIL_BUFFER_BIT : 0);
        }
        uint32_t earlyDepthClear = 0;   // comando (+1) do Clear de profundidade já feito no começo da passada

        void ExecuteClear(const ClearCommand& c, uint32_t position)
        {
            Surface* color = GetSurface(c.target, false, position);
            Surface* depth = GetSurface(c.target, true, position);
            GLbitfield mask = 0;
            if ((c.flags & 0xF) && color)
            {
                BeginWrite(*color, position, true);
                color->alphaKnown = true;
                color->alpha = c.color[3];
                mask |= GL_COLOR_BUFFER_BIT;
            }
            if ((c.flags & 0x30) && depth && earlyDepthClear != position + 1)
                mask |= ClearDepth(*depth, c, position);
            if (!mask)
                return;
            BindTarget(color ? color->texture : 0, depth && passDepth[position] ? depth->texture : 0);
            if (mask & GL_COLOR_BUFFER_BIT)
                loadColor = false;
            if ((mask & GL_DEPTH_BUFFER_BIT) && (mask & GL_STENCIL_BUFFER_BIT))
                loadDepth = false;
            CountLoads();
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_TRUE);
            glStencilMask(0xFF);
            stateKnown = false;
            glClearColor(c.color[0], c.color[1], c.color[2], c.color[3]);
            glClearDepthf(c.z);
            glClearStencil(GLint(depth ? depth->stencil : 0));
            glClear(mask);
        }

        void ExecuteResolve(const Frame& f, const ResolveCommand& r, uint32_t position)
        {
            Surface* s = GetSurface(r.target, r.depth, position);
            if (!s || !r.width || !r.height)
                return;
            Image& im = images[r.address];
            im.address = r.address;
            uint32_t w = std::min(r.width, s->fullWidth), h = std::min(r.height, s->fullHeight);
            bool whole = w == r.width && h == r.height;
            if (!whole && im.valid && im.width == r.width && im.height == r.height && im.depth == r.depth)
                Materialize(im);   // o que o Resolve não cobre continua como estava
            Detach(im);
            im.width = r.width;
            im.height = r.height;
            im.depth = r.depth;
            if (f.detailed)
            {
                static const char* dir = getenv("DMC3_DUMP_RESOLVES");   // pasta: cada resolve do quadro detalhado vira um arquivo
                static uint32_t sequence = 0;
                if (dir && !r.depth)
                    SavePixels((std::string(dir) + "/resolve_" + std::to_string(1000 + sequence++) + ".rgba").c_str(),
                        Framebuffer(s->texture, 0), Scaled(s->width), Scaled(s->height), true);
            }
            if (WillBeOverwritten(r.address, position + 1))
            {
                im.valid = false;
                stats.copiesAvoided++;
                return;
            }
            im.valid = true;
            if (whole && (w > s->width || h > s->height))
                Uncrop(*s, position);
            if (whole && w == s->width && h == s->height)
            {
                im.source = s;
                s->images.push_back(&im);
                return;
            }
            // só sobram as linhas e colunas que completam o último bloco da EDRAM (80x16 pixels), que nunca aparecem: a
            // superfície fica logo do tamanho da imagem
            if (whole && !s->neverCrop && !s->cropWidth && w <= s->width && h <= s->height && w + 80 > s->fullWidth && h + 16 > s->fullHeight)
            {
                BeginWrite(*s, position, false);
                s->cropWidth = w;
                s->cropHeight = h;
                Resize(*s, w, h, true);
                im.source = s;
                s->images.push_back(&im);
                return;
            }
            // menor que a superfície: copia agora e, se for sempre o mesmo pedaço, ela passa a ter esse tamanho
            if (whole && !s->neverCrop)
            {
                if (!s->cropWidth)
                {
                    s->cropWidth = w;
                    s->cropHeight = h;
                }
                else if (s->cropWidth != w || s->cropHeight != h)
                {
                    s->neverCrop = true;
                }
            }
            OwnTexture(im);
            Copy(s->texture, im.texture, im.depth, std::min(w, s->width), std::min(h, s->height), r.address, position);
            im.alphaKnown = false;
        }

        void SetAttributes(const Frame& f, const DrawCommand& d)
        {
            uint32_t count = std::min<uint32_t>(uint32_t(d.vs->fetches.size()), 16);
            GLuint bound = 0;
            for (uint32_t i = 0; i < 16; i++)
            {
                if ((i < count) != attributeEnabled[i])
                {
                    attributeEnabled[i] = i < count;
                    attributeEnabled[i] ? glEnableVertexAttribArray(i) : glDisableVertexAttribArray(i);
                }
                if (i >= count)
                    continue;
                const Attribute& a = f.attributes[d.attributes + i];
                if (attributeKnown[i] && a == boundAttributes[i])
                    continue;
                attributeKnown[i] = true;
                boundAttributes[i] = a;
                GLuint id = a.buffer ? At(buffers, a.buffer) : frameVertices[frameBuffer];
                if (bound != id)
                    glBindBuffer(GL_ARRAY_BUFFER, id);
                bound = id;
                GLenum type;
                switch (a.format)
                {
                case 6: type = a.isSigned ? GL_BYTE : GL_UNSIGNED_BYTE; break;
                case 7: type = a.isSigned ? GL_INT_2_10_10_10_REV : GL_UNSIGNED_INT_2_10_10_10_REV; break;
                case 25: case 26: type = a.isSigned ? GL_SHORT : GL_UNSIGNED_SHORT; break;
                case 31: case 32: type = GL_HALF_FLOAT; break;
                case 33: case 34: case 35: type = a.isSigned ? GL_INT : GL_UNSIGNED_INT; break;
                default: type = GL_FLOAT; break;
                }
                glVertexAttribPointer(i, GLint(xenos::VertexComponents(a.format)), type, GL_FALSE, a.stride,
                    reinterpret_cast<const void*>(size_t(a.offset)));
            }
        }

        const TextureBinding* Binding(const Frame& f, const DrawCommand& d, uint32_t slot)
        {
            for (uint32_t k = 0; k < d.textureCount; k++)
                if (f.bindings[d.textures + k].slot == slot)
                    return &f.bindings[d.textures + k];
            return nullptr;
        }

        // o viewport do desenho vai até as bordas da superfície (ou do pedaço dela em uso)?
        bool Fills(const Surface& c, const RenderState& s, const Target& t)
        {
            bool crop = c.cropWidth && !c.neverCrop;
            float right = s.viewport ? s.viewportX + s.viewportW : float(t.width), bottom = s.viewport ? s.viewportY + s.viewportH : float(t.height);
            return (!s.viewport || (s.viewportX <= 0 && s.viewportY <= 0)) && right >= float(crop ? c.cropWidth : c.fullWidth) &&
                bottom >= float(crop ? c.cropHeight : c.fullHeight);
        }

        // o alfa da imagem resolvida ligada a este slot é o mesmo na imagem inteira?
        bool ImageAlpha(const Frame& f, const DrawCommand& d, uint32_t slot, float& alpha)
        {
            const TextureBinding* b = Binding(f, d, slot);
            if (!b || !b->address)
                return false;
            auto it = images.find(b->address);
            if (it == images.end() || !it->second.valid)
            {
                alpha = 1;   // ainda não existe: a textura branca entra no lugar
                return true;
            }
            const Image& im = it->second;
            alpha = im.source ? im.source->alpha : im.alpha;
            return !im.depth && (im.source ? im.source->alphaKnown : im.alphaKnown);
        }

        // o desenho (que cobre a tela) copia a superfície nela mesma, pixel a pixel, sem mudar nada?
        bool SelfCopy(const Frame& f, const DrawCommand& d, const Surface& color)
        {
            if (!d.identity || !d.opaque)
                return false;
            const TextureBinding* b = Binding(f, d, uint32_t(d.ps->copySlot));
            auto it = b && b->address ? images.find(b->address) : images.end();
            if (it == images.end() || !it->second.valid || it->second.source != &color || it->second.width != color.width ||
                it->second.height != color.height || float(color.width) != d.state.viewportW || float(color.height) != d.state.viewportH)
                return false;
            const BlendState& blend = d.state.blend;
            bool sameColor = !blend.enable || (blend.control & 0xFFFF) == 1;
            // o alfa: não gravado, copiado também, ou zerado numa imagem em que já é zero
            uint32_t a = blend.control >> 16;
            bool zero = ((a >> 5) & 7) == 0 && ((a >> 8) & 0x1F) == 0 && ((a & 0x1F) == 0 || ((a & 0x1F) == 14 && blend.constant[3] == 0));
            bool sameAlpha = !(d.state.colorMask & 8) || !blend.enable || a == 1 || (zero && color.alphaKnown && color.alpha == 0);
            return sameColor && sameAlpha;
        }

        // o comando seguinte é outra passada de tela cheia no mesmo alvo que cobre toda a cor?
        bool HiddenByNext(const Frame& f, const DrawCommand& d, uint32_t position)
        {
            if (position + 1 >= f.commands.size() || f.commands[position + 1].type != Command::Draw)
                return false;
            const DrawCommand& n = f.draws[f.commands[position + 1].index];
            const RenderState &s = d.state, &o = n.state;
            return n.target == d.target && n.opaque && o.viewport == s.viewport && o.viewportX == s.viewportX && o.viewportY == s.viewportY &&
                o.viewportW == s.viewportW && o.viewportH == s.viewportH && !UsesDepth(d);
        }

        // lê uma imagem resolvida que ainda é a própria textura da superfície?
        bool ReadsTarget(const Frame& f, const DrawCommand& d, const Surface& color)
        {
            for (uint32_t k = 0; k < d.textureCount; k++)
            {
                uint32_t address = f.bindings[d.textures + k].address;
                auto it = address ? images.find(address) : images.end();
                if (it != images.end() && it->second.source == &color)
                    return it->second.width == color.width && it->second.height == color.height;
            }
            return false;
        }

        void ExecuteDraw(const Frame& f, const DrawCommand& d, uint32_t position)
        {
            const BlendState& blend = d.state.blend;
            // widescreen: só nos alvos 16:9 (a cena; mapas de sombra e reflexos têm outras proporções)
            float wide = 1.0f;
            if (f.displayMode == 3 && WindowWidth * 9 > WindowHeight * 16 &&
                std::abs(float(d.target.width) * 9 - float(d.target.height) * 16) < float(d.target.height) * 0.2f)
                wide = 16.0f * WindowHeight / (9.0f * WindowWidth);
            Surface* color = GetSurface(d.target, false, position);
            Surface* depth = GetSurface(d.target, true, position);
            const RenderState& s = d.state;
            float right = s.viewport ? s.viewportX + s.viewportW : float(d.target.width);
            float bottom = s.viewport ? s.viewportY + s.viewportH : float(d.target.height);
            bool usesDepth = UsesDepth(d), overwrite = false, keepAlpha = false;
            uint32_t shaderBlend = 0;    // mistura feita no shader (ShaderBlend), lendo a textura target
            GLuint target = 0;
            if (color)
            {
                if (std::min<float>(right, float(color->fullWidth)) > float(color->width) ||
                    std::min<float>(bottom, float(color->fullHeight)) > float(color->height))
                    Uncrop(*color, position);
                if (s.colorMask)
                {
                    bool fills = d.covers && Fills(*color, s, d.target);
                    if (fills && SelfCopy(f, d, *color))
                        return;
                    overwrite = fills && d.opaque;
                    uint32_t a = blend.control >> 16;
                    bool known = color->alphaKnown;
                    float alpha = color->alpha;
                    if (s.colorMask & 8)
                    {
                        // o alfa gravado é sempre zero? (fator zero, ou a constante do blend zerada: comum neste jogo) Ou uma cópia
                        // de uma imagem com o alfa conhecido?
                        bool zero = blend.enable && ((a >> 5) & 7) == 0 && ((a >> 8) & 0x1F) == 0 &&
                            ((a & 0x1F) == 0 || ((a & 0x1F) == 14 && blend.constant[3] == 0));
                        bool plain = !blend.enable || blend.control == 0x00010001;
                        if (zero)
                        {
                            known = overwrite || (known && alpha == 0);
                            alpha = 0;
                        }
                        else
                        {
                            known = overwrite && plain && d.ps->copySlot >= 0 && ImageAlpha(f, d, uint32_t(d.ps->copySlot), alpha);
                        }
                        // o desenho seguinte cobre toda a cor deste, que só servia para o alfa, já conhecido
                        if (overwrite && known && HiddenByNext(f, d, position))
                        {
                            BeginWrite(*color, position, true);
                            color->alphaKnown = true;
                            color->alpha = alpha;
                            return;
                        }
                    }
                    else
                    {
                        keepAlpha = true;
                        overwrite = overwrite && known;
                    }
                    // lê a própria imagem em que desenha: o resultado vai para outra textura, sem copiar esta
                    if (fills && !overwrite && !(d.ps->textureMask >> TargetSlot & 1) && ReadsTarget(f, d, *color))
                    {
                        shaderBlend = blend.enable ? blend.control : 0x00010001;
                        if (shaderBlend)
                        {
                            target = color->texture;
                            overwrite = true;
                            keepAlpha = false;
                        }
                    }
                    BeginWrite(*color, position, overwrite);
                    color->alphaKnown = known;
                    color->alpha = alpha;
                }
            }
            Program& program = GetProgram(d, blend.alphaTest ? blend.alphaFunc & 7 : 7, wide, shaderBlend, shaderBlend ? s.colorMask : 0);
            if (!program.ok)
            {
                boundProgram = 0;
                return;
            }
            if (depth && usesDepth)
            {
                if (std::min<float>(right, float(depth->fullWidth)) > float(depth->width) ||
                    std::min<float>(bottom, float(depth->fullHeight)) > float(depth->height))
                    Uncrop(*depth, position);
                bool stencilWrites = s.stencil.enable && (s.stencil.writeMask[0] | s.stencil.writeMask[1]);
                if ((s.depthTest && s.depthWrite) || stencilWrites)
                    BeginWrite(*depth, position, false);
                if (stencilWrites)
                    depth->stencilKnown = false;
            }
            // o alvo não pode ser lido como textura no mesmo desenho
            bool attachDepth = depth && passDepth[position], detachDepth = false;
            for (uint32_t k = 0; k < d.textureCount; k++)
            {
                uint32_t address = f.bindings[d.textures + k].address;
                auto it = address ? images.find(address) : images.end();
                if (it == images.end() || !it->second.source)
                    continue;
                if (it->second.source == color || (it->second.source == depth && usesDepth))
                    Materialize(it->second);
                else if (it->second.source == depth)
                    detachDepth = true;
            }
            GLuint colorTexture = color ? color->texture : 0;
            GLuint depthTexture = attachDepth && !detachDepth ? depth->texture : 0;
            // não troca de framebuffer só para deixar de ter a profundidade
            if (!depthTexture && !detachDepth && depth && boundFramebuffer && boundColor == colorTexture && boundDepth == depth->texture)
                depthTexture = boundDepth;
            if (!colorTexture && !depthTexture)
                return;
            // a passada vai apagar a profundidade antes de usá-la: apaga já no começo dela
            const ClearCommand* early = nullptr;
            if (depthTexture && (depthTexture != boundDepth || colorTexture != boundColor) && passDepthClear[position] && depth->stencilKnown)
            {
                early = &f.clears[f.commands[passDepthClear[position] - 1].index];
                earlyDepthClear = passDepthClear[position];
                ClearDepth(*depth, *early, position);
                depthTexture = depth->texture;
            }
            bool rebound = BindTarget(colorTexture, depthTexture);
            if (early)
            {
                loadDepth = false;
                glDepthMask(GL_TRUE);
                glStencilMask(0xFF);
                stateKnown = false;
                glClearDepthf(early->z);
                glClearStencil(GLint(depth->stencil));
                glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
            }
            if (overwrite)
                Discard(rebound, keepAlpha, color->alpha);
            CountLoads();

            if (boundProgram != program.id)
                glUseProgram(program.id);
            boundProgram = program.id;
            if (shaderBlend)
            {
                RenderState plain = s;
                plain.blend.enable = false;
                plain.colorMask = 0xF;
                ApplyState(plain, d.target, depthTexture != 0);
                if (program.blendConstant >= 0)
                    glUniform4fv(program.blendConstant, 1, blend.constant);
                glActiveTexture(GL_TEXTURE0 + TargetSlot);
                glBindTexture(GL_TEXTURE_2D, target);
                glBindSampler(TargetSlot, 0);
                boundTextures[TargetSlot] = target;
                boundSamplers[TargetSlot] = 0;
            }
            else
            {
                ApplyState(s, d.target, depthTexture != 0);
            }

            if (program.constantsFrame != f.number || program.constantsOffset != d.constants)
            {
                const float* values = f.constants.data() + size_t(d.constants) * 4;
                SendConstants(program.id, program.vs, values);
                SendConstants(program.id, program.ps, values + size_t(d.vs->constantCount) * 4);
                program.constantsFrame = f.number;
                program.constantsOffset = d.constants;
            }
            if (program.bools >= 0 && (!program.boolsSent || memcmp(program.sentBools, d.bools, sizeof(d.bools)) != 0))
            {
                glUniform1uiv(program.bools, 8, d.bools);
                memcpy(program.sentBools, d.bools, sizeof(d.bools));
                program.boolsSent = true;
            }
            if (program.alphaRef >= 0 && program.sentAlphaRef != blend.alphaRef)
                glUniform1f(program.alphaRef, program.sentAlphaRef = blend.alphaRef);
            if (program.wideScale >= 0 && program.sentWide != wide)
                glUniform1f(program.wideScale, program.sentWide = wide);

            for (uint32_t k = 0; k < d.textureCount; k++)
            {
                const TextureBinding& b = f.bindings[d.textures + k];
                GLuint id = 0;
                bool isDepth = false;
                if (b.address)
                {
                    auto it = images.find(b.address);
                    if (it != images.end() && it->second.valid)
                    {
                        id = it->second.source ? it->second.source->texture : it->second.texture;
                        isDepth = it->second.depth;
                    }
                }
                else if (b.handle)
                {
                    id = At(textures, b.handle);
                }
                // só as texturas convertidas da memória têm mipmaps (as resolvidas e a branca, não)
                GLuint sampler = Sampler(b, id && !b.address, isDepth);
                if (!id)
                    id = whiteTexture;
                if (boundTextures[b.slot] != id)
                {
                    glActiveTexture(GL_TEXTURE0 + b.slot);
                    glBindTexture(GL_TEXTURE_2D, id);
                    boundTextures[b.slot] = id;
                }
                if (boundSamplers[b.slot] != sampler)
                    glBindSampler(b.slot, sampler);
                boundSamplers[b.slot] = sampler;
                if (program.sizes[b.slot] >= 0)
                {
                    uint32_t size = uint32_t(b.width) << 16 | b.height;
                    if (program.sentSizes[b.slot] != size)
                        glUniform2f(program.sizes[b.slot], b.width, b.height);
                    program.sentSizes[b.slot] = size;
                }
            }

            SetAttributes(f, d);
            static const GLenum Modes[] = { GL_TRIANGLES, GL_POINTS, GL_LINES, GL_LINE_STRIP, GL_TRIANGLES, GL_TRIANGLE_FAN, GL_TRIANGLE_STRIP };
            GLenum mode = Modes[d.primitive < 7 ? d.primitive : 0];
            if (d.indexBytes)
            {
                BindIndexBuffer(d.indexBuffer ? At(buffers, d.indexBuffer) : frameIndices[frameBuffer]);
#ifndef DMC3_GLES
                if (restartBytes != d.indexBytes)
                    glPrimitiveRestartIndex(d.indexBytes == 2 ? 0xFFFF : 0xFFFFFFFF);
                restartBytes = d.indexBytes;
#endif
                glDrawElements(mode, GLsizei(d.count), d.indexBytes == 2 ? GL_UNSIGNED_SHORT : GL_UNSIGNED_INT,
                    reinterpret_cast<const void*>(size_t(d.indexOffset)));
            }
            else
            {
                glDrawArrays(mode, 0, GLsizei(d.count));
            }
        }

        // ---- por cima da imagem do jogo ----
        void BeginOverlay()
        {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(0, 0, WindowWidth, WindowHeight);
            glDisable(GL_DEPTH_TEST);
            glDisable(GL_STENCIL_TEST);
            glDisable(GL_CULL_FACE);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glEnable(GL_BLEND);
            glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
            for (GLuint i = 0; i < 16; i++)
                if (attributeEnabled[i])
                    glDisableVertexAttribArray(i);
            memset(attributeEnabled, 0, sizeof(attributeEnabled));
        }

        // aviso da troca de estilo: o nome do estilo novo aparece acima da barra de vida, na cor do estilo, e o emblema à
        // esquerda da barra brilha nessa cor; some depois de ~2 s. Posições em frações da imagem do jogo (a HUD de 1280x720),
        // convertidas pelo retângulo onde a imagem foi desenhada (OutX/OutY/OutW/OutH), então acompanha os modos de tela
        void DrawStyleBanner(uint32_t styleIndex, float t)
        {
            constexpr float FadeIn = 0.12f, Hold = 1.4f, FadeOut = 0.5f;
            if (t < 0 || t > Hold + FadeOut || styleIndex >= 6)
                return;
            float alpha = t < FadeIn ? t / FadeIn : t < Hold ? 1.0f : 1.0f - (t - Hold) / FadeOut;
            static const float Colors[6][3] = {
                { 0.90f, 0.12f, 0.10f },   // Swordmaster: vermelho
                { 0.25f, 0.50f, 1.00f },   // Gunslinger: azul
                { 1.00f, 0.80f, 0.15f },   // Trickster: amarelo
                { 0.25f, 0.85f, 0.25f },   // Royalguard: verde
                { 0.70f, 0.30f, 1.00f },   // Quicksilver: roxo
                { 1.00f, 0.40f, 0.15f },   // Doppelganger: laranja
            };
            const float* color = Colors[styleIndex];

            static GLuint program = 0, names[6] = {};
            static GLint rect = -1, tint = -1, mode = -1, sampler = -1;
            if (!program)
            {
                // um quadrilátero por desenho: rect = (x0, y0, x1, y1) em coordenadas de recorte; mode 0 texto (alfa da
                // textura), 1 brilho radial
                bool ok;
                program = Link("uniform vec4 rect;\nout vec2 uv;\n"
                    "void main()\n{\n    vec2 c = vec2(float(gl_VertexID & 1), float(gl_VertexID >> 1));\n"
                    "    uv = vec2(c.x, 1.0 - c.y);\n    gl_Position = vec4(mix(rect.xy, rect.zw, c), 0.0, 1.0);\n}\n",
                    "uniform vec4 tint;\nuniform int mode;\nuniform sampler2D T;\nin vec2 uv;\nlayout(location = 0) out vec4 o;\n"
                    "void main()\n{\n    float a = mode == 0 ? texture(T, uv).r : pow(max(0.0, 1.0 - length(uv * 2.0 - 1.0)), 2.0);\n"
                    "    o = vec4(tint.rgb, tint.a * a);\n}\n", 3, 4, ok);
                rect = glGetUniformLocation(program, "rect");
                tint = glGetUniformLocation(program, "tint");
                mode = glGetUniformLocation(program, "mode");
                sampler = glGetUniformLocation(program, "T");
                glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
                for (int i = 0; i < 6; i++)
                {
                    const stylenames::Image& image = stylenames::Images[i];
                    names[i] = NewTexture(GL_LINEAR);
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, image.width, image.height, 0, GL_RED, GL_UNSIGNED_BYTE, image.alpha);
                }
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            }
            BeginOverlay();
            glUseProgram(program);
            glUniform1i(sampler, 0);
            glActiveTexture(GL_TEXTURE0);
            glBindSampler(0, 0);
            // fração da imagem do jogo (x para a direita, y para baixo) -> coordenadas de recorte da janela
            auto quad = [&](float fx0, float fy0, float fx1, float fy1) {
                auto cx = [&](float f) { return (OutX + f * OutW) / float(WindowWidth) * 2.0f - 1.0f; };
                auto cy = [&](float f) { return (OutY + (1.0f - f) * OutH) / float(WindowHeight) * 2.0f - 1.0f; };
                glUniform4f(rect, cx(fx0), cy(fy1), cx(fx1), cy(fy0));
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            };
            // brilho do emblema (soma de luz): um clarão que se abre na troca e um halo que fica enquanto o nome aparece
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE, GL_ZERO, GL_ONE);
            glUniform1i(mode, 1);
            constexpr float OrbX = 0.116f, OrbY = 0.105f;
            float imageAspect = float(OutW) / float(OutH);
            auto glow = [&](float radius, float a) {
                glUniform4f(tint, color[0], color[1], color[2], a);
                quad(OrbX - radius / imageAspect, OrbY - radius, OrbX + radius / imageAspect, OrbY + radius);
            };
            float burst = std::min(t / 0.35f, 1.0f);
            glow(0.05f + 0.07f * burst, (1.0f - burst) * 0.9f);
            glow(0.075f, 0.55f * alpha);
            // nome: sombra escura e o texto na cor do estilo, entrando da esquerda
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            glUniform1i(mode, 0);
            const stylenames::Image& image = stylenames::Images[styleIndex];
            glBindTexture(GL_TEXTURE_2D, names[styleIndex]);
            float height = 0.066f, width = height * float(image.width) / float(image.height) / imageAspect;
            float slide = (1.0f - std::min(t / 0.2f, 1.0f)) * 0.02f;
            float x = 0.168f - slide, y = 0.018f;
            glUniform4f(tint, 0.0f, 0.0f, 0.0f, 0.85f * alpha);
            quad(x + 0.002f, y + 0.004f, x + 0.002f + width, y + 0.004f + height);
            glUniform4f(tint, color[0], color[1], color[2], alpha);
            quad(x, y, x + width, y + height);
        }

        // controles na tela (touch_controls.cpp): triângulos em pixels da janela, com transparência
        void DrawTouchOverlay(const Frame& f)
        {
            if (!f.overlayCount)
                return;
            static GLuint program = 0;
            static GLint size = -1;
            if (!program)
            {
                bool ok;
                program = Link("layout(location = 0) in vec2 p;\nlayout(location = 1) in vec4 c;\nout vec4 color;\nuniform vec2 size;\n"
                    "void main()\n{\n    color = c;\n    gl_Position = vec4(p.x / size.x * 2.0 - 1.0, 1.0 - p.y / size.y * 2.0, 0.0, 1.0);\n}\n",
                    "in vec4 color;\nlayout(location = 0) out vec4 o;\nvoid main()\n{\n    o = color;\n}\n", 1, 2, ok);
                size = glGetUniformLocation(program, "size");
            }
            BeginOverlay();
            glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
            glUseProgram(program);
            glUniform2f(size, float(WindowWidth), float(WindowHeight));
            glBindBuffer(GL_ARRAY_BUFFER, frameVertices[frameBuffer]);
            glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<const void*>(size_t(f.overlayOffset)));
            glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, 24, reinterpret_cast<const void*>(size_t(f.overlayOffset) + 8));
            glEnableVertexAttribArray(0);
            glEnableVertexAttribArray(1);
            attributeEnabled[0] = attributeEnabled[1] = true;
            glDrawArrays(GL_TRIANGLES, 0, GLsizei(f.overlayCount));
        }

        void PresentImage(const Frame& f)
        {
            // área da imagem na janela, pelo modo de tela (touch_controls): 0 preenche a janela inteira (estica), 1 16:9 com
            // faixas, 2 zoom (16:9 na largura toda, cortando em cima e embaixo), 3 widescreen (a cena já sai na proporção da
            // janela, ver ExecuteDraw)
            OutW = WindowWidth;
            OutH = WindowWidth * 9 / 16;
            if (f.displayMode == 0 || f.displayMode == 3)
            {
                OutH = WindowHeight;
            }
            else if (f.displayMode == 1 && OutH > WindowHeight)
            {
                OutH = WindowHeight;
                OutW = WindowHeight * 16 / 9;
            }
            OutX = (WindowWidth - OutW) / 2;
            OutY = (WindowHeight - OutH) / 2;

            // imagem a mostrar, em pixels
            GLuint source = 0;
            GLsizei sourceW = 0, sourceH = 0;
            int x = OutX, y = OutY, w = OutW, h = OutH;
            auto it = images.find(f.frontBuffer);
            if (it != images.end() && it->second.valid && !it->second.depth)
            {
                source = it->second.source ? it->second.source->texture : it->second.texture;
                sourceW = Scaled(it->second.width);
                sourceH = Scaled(it->second.height);
            }
            if (f.detailed)
                fprintf(stderr, "[debug] apresentação: front buffer %08X %s\n", f.frontBuffer, source ? "resolvido" : "desconhecido");
            // DMC3_SHOW_RT=<endereço da superfície>: mostra um render target direto (diagnóstico)
            static const uint32_t show = getenv("DMC3_SHOW_RT") ? uint32_t(strtoul(getenv("DMC3_SHOW_RT"), nullptr, 16)) : 0;
            auto shown = show ? colorSurfaces.find(show) : colorSurfaces.end();
            if (shown != colorSurfaces.end())
            {
                source = shown->second.texture;
                sourceW = Scaled(shown->second.width);
                sourceH = Scaled(shown->second.height);
            }
            // vídeo nativo (video_player.cpp) no lugar do jogo, com faixas pretas se a proporção não for 16:9
            if (f.video)
            {
                static GLuint videoTexture = 0;
                static uint32_t videoWidth = 0, videoHeight = 0;
                if (f.videoFresh)
                {
                    bool same = videoTexture && videoWidth == f.videoWidth && videoHeight == f.videoHeight;
                    if (!videoTexture)
                        videoTexture = NewTexture(GL_LINEAR);
                    BindForUpload(videoTexture);
                    videoWidth = f.videoWidth;
                    videoHeight = f.videoHeight;
                    if (same)
                        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(videoWidth), GLsizei(videoHeight), GL_RGBA, GL_UNSIGNED_BYTE, f.videoPixels.data());
                    else
                        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, GLsizei(videoWidth), GLsizei(videoHeight), 0, GL_RGBA, GL_UNSIGNED_BYTE, f.videoPixels.data());
                }
                source = videoWidth && videoHeight ? videoTexture : 0;
                sourceW = GLsizei(videoWidth);
                sourceH = GLsizei(videoHeight);
                h = int(OutW / f.videoAspect);
                if (h > OutH)
                {
                    h = OutH;
                    w = int(OutH * f.videoAspect);
                }
                x = OutX + (OutW - w) / 2;
                y = OutY + (OutH - h) / 2;
            }

            GLuint read = source ? Framebuffer(source, 0) : 0;
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glClearColor(0, 0, 0, 1);
            glClear(GL_COLOR_BUFFER_BIT);
            if (source)
            {
                // a imagem do console tem a linha 0 em cima; a janela do GL, embaixo
                glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
                glBlitFramebuffer(0, 0, sourceW, sourceH, x, y + h, x + w, y, GL_COLOR_BUFFER_BIT, GL_LINEAR);
                // capturas: o brilho da imagem do jogo separa um desenho preto de uma janela que o sistema não deixou ler
                if (!f.screenshots.empty())
                {
                    std::vector<uint8_t> pixels(size_t(sourceW) * size_t(sourceH) * 4);
                    glReadPixels(0, 0, sourceW, sourceH, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
                    uint64_t sum = 0;
                    for (size_t i = 0; i < pixels.size(); i += 4)
                        sum += pixels[i] + pixels[i + 1] + pixels[i + 2];
                    fprintf(stderr, "[gl] quadro %llu: imagem do jogo com brilho médio %.2f\n", (unsigned long long)f.number,
                        double(sum) / double(pixels.size() / 4 * 3));
                }
            }
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
        }

        // DMC3_DETECT_BLACK=1: quando, com o Dante na missão, mais da metade do quadro sai preto exato, um dos próximos é
        // detalhado e capturado (diagnóstico da tela preta perto da câmera). Até 6 vezes, com intervalo de 5 segundos.
        void DetectBlack(uint64_t frame)
        {
            static uint32_t triggers = 0;
            static uint64_t lastTrigger = 0;
            std::vector<uint8_t> row(size_t(WindowWidth) * 4);
            uint32_t dark = 0, total = 0;
            for (int y = WindowHeight / 10; y < WindowHeight; y += WindowHeight / 10)
            {
                glReadPixels(0, y, WindowWidth, 1, GL_RGBA, GL_UNSIGNED_BYTE, row.data());
                for (int x = 0; x < WindowWidth; x += 8, total++)
                    dark += (row[x * 4] | row[x * 4 + 1] | row[x * 4 + 2]) == 0;   // preto exato (cor do Clear)
            }
            if (dark * 100 <= total * 50 || triggers >= 6 || frame <= lastTrigger + 300)
                return;
            triggers++;
            lastTrigger = frame;
            char name[64];
            snprintf(name, sizeof(name), "preto_%llu", (unsigned long long)frame);
            fprintf(stderr, "[gl] quadro %llu quase todo preto (%u%%): detalhando um dos próximos\n", (unsigned long long)frame,
                dark * 100 / total);
            RequestScreenshot(name);
        }
    }

    namespace gl
    {
        void Create()
        {
            // DMC3_TOUCH no PC: o mouse gera toques, para testar os controles na tela
            if (getenv("DMC3_TOUCH"))
                SDL_SetHint(SDL_HINT_MOUSE_TOUCH_EVENTS, "1");
            if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
            {
                fprintf(stderr, "[gl] SDL_Init falhou: %s\n", SDL_GetError());
                std::abort();
            }
#ifdef DMC3_GLES
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            // ES 3.0 basta (shaders #version 300 es) e funciona também no emulador; a tela principal não precisa de
            // profundidade (o jogo desenha em framebuffers próprios)
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
            window = SDL_CreateWindow("Devil May Cry 3", 0, 0, SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN);
#else
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
            SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
            // DMC3_WINDOW=<largura>x<altura>[+-x+-y]: outro tamanho de janela (por exemplo, para testar o widescreen no PC)
            // e a posição dela (para abrir os testes em outro monitor)
            int x = int(SDL_WINDOWPOS_UNDEFINED), y = int(SDL_WINDOWPOS_UNDEFINED);
            if (const char* size = getenv("DMC3_WINDOW"))
                sscanf(size, "%dx%d%d%d", &WindowWidth, &WindowHeight, &x, &y);
            SDL_PropertiesID properties = SDL_CreateProperties();
            SDL_SetStringProperty(properties, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Devil May Cry 3 (recompilado)");
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_X_NUMBER, x);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_Y_NUMBER, y);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, WindowWidth);
            SDL_SetNumberProperty(properties, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, WindowHeight);
            SDL_SetBooleanProperty(properties, SDL_PROP_WINDOW_CREATE_OPENGL_BOOLEAN, true);
            window = SDL_CreateWindowWithProperties(properties);
            SDL_DestroyProperties(properties);
#endif
            context = window ? SDL_GL_CreateContext(window) : nullptr;
            if (!context)
            {
                fprintf(stderr, "[gl] não foi possível criar a janela/contexto: %s\n", SDL_GetError());
                std::abort();
            }
#ifndef DMC3_GLES
#define LOAD(type, name) name = reinterpret_cast<type>(SDL_GL_GetProcAddress(#name));
            GL_FUNCTIONS(LOAD)
#undef LOAD
#endif
            fprintf(stderr, "[gl] %s / %s\n", reinterpret_cast<const char*>(glGetString(GL_RENDERER)),
                reinterpret_cast<const char*>(glGetString(GL_VERSION)));
            if (char* pref = SDL_GetPrefPath("dmc3port", "DevilMayCry3"))
            {
                cacheDir = std::string(pref) + "programas/";
                SDL_free(pref);
#ifdef DMC3_GLES
                SDL_CreateDirectory(cacheDir.c_str());
#endif
            }

            glGenVertexArrays(1, &vao);
            glBindVertexArray(vao);
            glGenBuffers(FrameBuffers, frameVertices);
            glGenBuffers(FrameBuffers, frameIndices);

            uint32_t white = 0xFFFFFFFF;
            whiteTexture = NewTexture(GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);

#ifdef DMC3_GLES
            glEnable(GL_PRIMITIVE_RESTART_FIXED_INDEX);   // índice máximo do tipo
#else
            glEnable(GL_PRIMITIVE_RESTART);
#endif
            Detach();
        }

        void Attach()
        {
            if (!SDL_GL_MakeCurrent(window, context))
                fprintf(stderr, "[gl] contexto recusado: %s\n", SDL_GetError());
            SDL_GL_SetSwapInterval(getenv("DMC3_NO_VSYNC") ? 0 : 1);   // sem vsync: medições de tempo sem a espera do driver
            ForgetState();
        }

        void Detach()
        {
            SDL_GL_MakeCurrent(window, nullptr);
        }

        void WindowSize(int& width, int& height)
        {
            SDL_GetWindowSizeInPixels(window, &width, &height);
        }

        void Execute(const Frame& f)
        {
            uint64_t start = platform::NowNs();
            stats = {};
            detailed = f.detailed;
            WindowWidth = f.windowWidth;
            WindowHeight = f.windowHeight;
            ForgetState();
            if (f.scale != scale)
                Rescale(f.scale);
            Upload(f);
            BuildEvents(f);
            earlyDepthClear = 0;
            BuildPasses(f);
            static const bool check = getenv("DMC3_GL_CHECK") != nullptr;   // teste: erros do GL a cada comando
            for (uint32_t i = 0; i < f.commands.size(); i++)
            {
                const Command& c = f.commands[i];
                switch (c.type)
                {
                case Command::Draw: ExecuteDraw(f, f.draws[c.index], i); break;
                case Command::Clear: ExecuteClear(f.clears[c.index], i); break;
                case Command::Resolve: ExecuteResolve(f, f.resolves[c.index], i); break;
                }
                static int reported = 0;
                if (check && reported < 20)
                    while (GLenum error = glGetError())
                        if (reported++ < 20)
                            fprintf(stderr, "[gl] erro %X no comando %u (tipo %u) do quadro %llu\n", error, i, c.type, (unsigned long long)f.number);
            }
            PresentImage(f);
            if (f.detectBlack)
                DetectBlack(f.number);
            DrawStyleBanner(f.bannerStyle, f.bannerTime);
            DrawTouchOverlay(f);
            for (const std::string& path : f.screenshots)
                SavePixels(path.c_str(), 0, WindowWidth, WindowHeight, false);
            for (uint32_t handle : f.freedBuffers)
            {
                GLuint& id = At(buffers, handle);
                if (boundIndices == id)
                    boundIndices = 0;
                if (id)
                    glDeleteBuffers(1, &id);
                id = 0;
            }
            for (uint32_t handle : f.freedTextures)
            {
                GLuint& id = At(textures, handle);
                if (id)
                    glDeleteTextures(1, &id);
                id = 0;
            }
            uint64_t drawn = platform::NowNs();
            SDL_GL_SwapWindow(window);
            stats.frames = 1;
            stats.draw = drawn - start;
            stats.swap = platform::NowNs() - drawn;
            AddDrawStats(stats);
        }
    }
}

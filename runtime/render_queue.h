// O quadro gravado pela thread do jogo (renderer.cpp) e executado pela thread de desenho (renderer_gl.cpp).
#pragma once

#include "renderer.h"

#include <cstdint>
#include <string>
#include <vector>

namespace renderer
{
    // atributo de vértice no GL: buffer 0 é o dos dados do quadro (Frame::vertices); os outros são fixos (Frame::buffers)
    struct Attribute
    {
        uint32_t buffer = 0, offset = 0;
        uint16_t stride = 0;
        uint8_t format = 0;       // formato da Xenos (xenos::VertexComponents)
        bool isSigned = false;
        bool operator==(const Attribute&) const = default;
    };

    struct TextureBinding
    {
        uint32_t slot = 0;
        uint32_t handle = 0;      // textura da memória do console (Frame::textures); 0 = resolvida em address, ou a branca
        uint32_t address = 0;     // != 0: imagem que veio de um Resolve
        uint16_t width = 0, height = 0;
        uint8_t clampX = 2, clampY = 2, magFilter = 1, minFilter = 1, mipFilter = 2;
        bool operator==(const TextureBinding&) const = default;
    };

    struct DrawCommand
    {
        const xenos::Shader* vs = nullptr;
        const xenos::Shader* ps = nullptr;
        uint64_t vsKey = 0, psKey = 0;
        uint32_t constants = 0;                       // posição em Frame::constants (vec4)
        uint32_t attributes = 0;                      // posição em Frame::attributes, um por vfetch
        uint32_t textures = 0, textureCount = 0;      // posição em Frame::bindings
        uint32_t bools[8] = {};
        uint32_t primitive = 4;                       // 1 pontos, 2 linhas, 3 tira de linhas, 4 triângulos, 5 leque, 6 tira
        uint32_t indexBytes = 0;                      // 0 = sem índices, 2 ou 4
        uint32_t indexBuffer = 0, indexOffset = 0;    // como nos atributos (0 = Frame::indices)
        uint32_t count = 0;                           // índices, ou vértices sem índices
        // passada de tela cheia: um retângulo que cobre o viewport inteiro, sem testes que descartem pixels
        bool covers = false;
        bool opaque = false;                          // ... e nem a mistura nem a máscara usam a cor que já está no alvo
        bool identity = false;                        // ... e a textura copiada (Shader::copySlot) cai pixel a pixel
        RenderState state;
        Target target;
    };

    struct ClearCommand
    {
        Target target;
        uint32_t flags = 0, stencil = 0;
        float color[4] = {}, z = 1;
    };

    struct ResolveCommand
    {
        Target target;
        uint32_t address = 0, width = 0, height = 0;
        bool depth = false;
    };

    struct Command
    {
        enum Type : uint32_t { Draw, Clear, Resolve } type;
        uint32_t index;   // na lista do tipo
    };

    // dados novos de um buffer fixo, em Frame::bufferData
    struct BufferUpload
    {
        uint32_t handle, offset, size;
        bool index;
    };

    struct TextureUpload
    {
        uint32_t handle, width, height;
        std::vector<uint32_t> pixels;   // RGBA8, linha 0 em cima
    };

    struct Frame
    {
        uint64_t number = 0;
        uint32_t frontBuffer = 0;
        int windowWidth = 1280, windowHeight = 720;
        int displayMode = 1;        // touch::DisplayMode
        float scale = 1;            // escala de resolução (touch::ResolutionScale)
        bool detailed = false;      // diagnóstico (DMC3_DEBUG_FRAME)

        std::vector<Command> commands;
        std::vector<DrawCommand> draws;
        std::vector<ClearCommand> clears;
        std::vector<ResolveCommand> resolves;
        std::vector<Attribute> attributes;
        std::vector<TextureBinding> bindings;
        std::vector<float> constants;
        std::vector<uint8_t> vertices, indices;   // o que só vale neste quadro

        std::vector<BufferUpload> buffers;
        std::vector<uint8_t> bufferData;
        std::vector<TextureUpload> textures;
        size_t textureCount = 0;                  // usadas em textures (os vetores de pixels são reaproveitados)
        std::vector<uint32_t> freedBuffers, freedTextures;

        // por cima da imagem do jogo
        bool video = false, videoFresh = false;   // vídeo nativo ocupando a tela; quadro novo em videoPixels
        uint32_t videoWidth = 0, videoHeight = 0;
        double videoAspect = 16.0 / 9;
        std::vector<uint8_t> videoPixels;
        float bannerTime = -1;                    // aviso de troca de estilo: segundos desde a troca (< 0 = nada)
        uint32_t bannerStyle = 0;
        uint32_t overlayOffset = 0, overlayCount = 0;   // controles na tela, em vertices: x, y, r, g, b, a

        std::vector<std::string> screenshots;     // arquivos a gravar depois de desenhar
        bool detectBlack = false;                 // DMC3_DETECT_BLACK

        void Reset()
        {
            commands.clear();
            draws.clear();
            clears.clear();
            resolves.clear();
            attributes.clear();
            bindings.clear();
            constants.clear();
            vertices.clear();
            indices.clear();
            buffers.clear();
            bufferData.clear();
            textureCount = 0;
            freedBuffers.clear();
            freedTextures.clear();
            screenshots.clear();
            video = videoFresh = detailed = detectBlack = false;
            bannerTime = -1;
            overlayCount = 0;
            // depois de uma carga de fase, não segura a memória dos envios grandes
            if (textures.size() > 8)
                textures.clear();
            if (bufferData.capacity() > (4u << 20))
                bufferData.shrink_to_fit();
        }
    };

    // o lado do OpenGL (renderer_gl.cpp)
    namespace gl
    {
        void Create();    // janela e contexto, na thread do jogo; o contexto fica solto
        void Attach();    // a thread atual passa a usar o contexto
        void Detach();
        void WindowSize(int& width, int& height);
        void Execute(const Frame& frame);   // desenha e apresenta
    }

    // tempos e contagens da thread de desenho desde o último relatório (gpu.cpp)
    struct DrawStats
    {
        uint64_t frames = 0, draw = 0, swap = 0, uploadBytes = 0, copies = 0, copiesAvoided = 0, passes = 0;
        uint64_t traffic = 0;   // estimativa de bytes que uma GPU de celular (em blocos) lê e grava nos alvos
    };
    DrawStats TakeDrawStats();
    void AddDrawStats(const DrawStats& s);
}

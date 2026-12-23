// Build-time only. The desktop process never loads D3DCompiler or parses HLSL.
#include "../src/shaders.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <cstdio>

int main() {
    const std::string source = "#define FC_COMPUTE 1\n" + fc::GetFluidCursorHLSL() + fc::kTileComputeHLSL;
    Microsoft::WRL::ComPtr<ID3DBlob> shader, diagnostics;
    HRESULT hr = D3DCompile(source.data(), source.size(), "shaders.h", nullptr, nullptr,
                            "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &shader, &diagnostics);
    if (diagnostics) std::fputs(static_cast<const char*>(diagnostics->GetBufferPointer()), stderr);
    if (FAILED(hr)) return 1;
    std::puts("static constexpr unsigned char kTileShader[] = {");
    auto bytes = static_cast<const unsigned char*>(shader->GetBufferPointer());
    for (size_t i = 0; i < shader->GetBufferSize(); ++i)
        std::printf("%u,%s", bytes[i], i % 24 == 23 ? "\n" : "");
    std::puts("\n};");
    return std::fflush(stdout) == 0 ? 0 : 1;
}

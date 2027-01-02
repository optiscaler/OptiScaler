#pragma once

#include <d3d11_1.h>
#include <wrl/client.h>

// Restores the D3D11 state that ImGui_ImplDX11_RenderDrawData changes but doesn't put back:
// the D3D11.1 range of the first VS constant buffer and the HS, DS and CS shaders
class MenuState_Dx11
{
  private:
    template <typename T> struct ShaderState
    {
        Microsoft::WRL::ComPtr<T> shader;
        ID3D11ClassInstance* instances[256] = {}; // 256 is the limit of the SetShader calls
        UINT instanceCount = 256;

        ~ShaderState()
        {
            for (UINT i = 0; i < instanceCount; i++)
            {
                if (instances[i] != nullptr)
                    instances[i]->Release();
            }
        }

        ID3D11ClassInstance* const* Instances() const { return instanceCount > 0 ? instances : nullptr; }
    };

    ID3D11DeviceContext* _context = nullptr;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext1> _context1;

    ShaderState<ID3D11HullShader> _hs;
    ShaderState<ID3D11DomainShader> _ds;
    ShaderState<ID3D11ComputeShader> _cs;

    Microsoft::WRL::ComPtr<ID3D11Buffer> _vsConstantBuffer;
    UINT _firstConstant = 0;
    UINT _numConstants = 0;

  public:
    explicit MenuState_Dx11(ID3D11DeviceContext* InContext) : _context(InContext)
    {
        _context->HSGetShader(_hs.shader.GetAddressOf(), _hs.instances, &_hs.instanceCount);
        _context->DSGetShader(_ds.shader.GetAddressOf(), _ds.instances, &_ds.instanceCount);
        _context->CSGetShader(_cs.shader.GetAddressOf(), _cs.instances, &_cs.instanceCount);

        // Without D3D11.1 there are no ranges, ImGui restores the buffer itself
        if (SUCCEEDED(_context->QueryInterface(IID_PPV_ARGS(_context1.GetAddressOf()))))
            _context1->VSGetConstantBuffers1(0, 1, _vsConstantBuffer.GetAddressOf(), &_firstConstant, &_numConstants);
    }

    ~MenuState_Dx11()
    {
        _context->HSSetShader(_hs.shader.Get(), _hs.Instances(), _hs.instanceCount);
        _context->DSSetShader(_ds.shader.Get(), _ds.Instances(), _ds.instanceCount);
        _context->CSSetShader(_cs.shader.Get(), _cs.Instances(), _cs.instanceCount);

        if (_context1 != nullptr)
            _context1->VSSetConstantBuffers1(0, 1, _vsConstantBuffer.GetAddressOf(), &_firstConstant, &_numConstants);
    }

    MenuState_Dx11(const MenuState_Dx11&) = delete;
    MenuState_Dx11& operator=(const MenuState_Dx11&) = delete;
};

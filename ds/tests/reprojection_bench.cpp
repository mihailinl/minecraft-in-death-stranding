// Hardware GPU microbenchmark + image comparison of extracted production shader math.
// Not an end-to-end game benchmark. See tools/benchmark_reprojection.py.
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <vector>
using Microsoft::WRL::ComPtr;
constexpr unsigned W = 1920, H = 1080;
void check(HRESULT hr) { if (FAILED(hr)) throw std::runtime_error("D3D failure " + std::to_string(hr)); }
ComPtr<ID3DBlob> compile(const std::filesystem::path &path)
{
	ComPtr<ID3DBlob> code, errors;
	const HRESULT hr = D3DCompileFromFile(path.c_str(), nullptr, nullptr, "main", "ps_5_0",
		D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
	if (errors) std::cerr << static_cast<const char *>(errors->GetBufferPointer());
	check(hr);
	return code;
}
struct Pixel { float u, v, depth, hit; };
int main(int argc, char **argv) try
{
	if (argc != 2) throw std::runtime_error("usage: reprojection_bench.exe <HLSL directory>");
	ComPtr<ID3D11Device> device;
	ComPtr<ID3D11DeviceContext> context;
	D3D_FEATURE_LEVEL level;
	check(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
		D3D11_SDK_VERSION, &device, &level, &context));
	ComPtr<IDXGIDevice> dxgi;
	ComPtr<IDXGIAdapter> adapter;
	check(device.As(&dxgi)); check(dxgi->GetAdapter(&adapter));
	DXGI_ADAPTER_DESC adapterDesc{}; check(adapter->GetDesc(&adapterDesc));
	std::wcout << L"GPU: " << adapterDesc.Description << L"; 1920x1080 hot path only\n";
	ComPtr<ID3D11PixelShader> shaders[2];
	for (unsigned i = 0; i < 2; ++i)
	{
		const auto code = compile(std::filesystem::path(argv[1]) / (i ? "optimized.hlsl" : "baseline.hlsl"));
		check(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shaders[i]));
	}
	const char *vertex = "void main(uint id:SV_VertexID,out float4 p:SV_Position,out float2 uv:TEXCOORD){"
		"uv=float2((id<<1)&2,id&2);p=float4(uv*float2(2,-2)+float2(-1,1),0,1);}";
	ComPtr<ID3DBlob> vsCode;
	check(D3DCompile(vertex, std::strlen(vertex), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsCode, nullptr));
	ComPtr<ID3D11VertexShader> vs;
	check(device->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs));
	context->VSSetShader(vs.Get(), nullptr, 0);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	const D3D11_VIEWPORT viewport{0, 0, float(W), float(H), 0, 1};
	context->RSSetViewports(1, &viewport);
	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = W; desc.Height = H; desc.MipLevels = desc.ArraySize = 1;
	desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; desc.SampleDesc.Count = 1;
	desc.Usage = D3D11_USAGE_DEFAULT; desc.BindFlags = D3D11_BIND_RENDER_TARGET;
	ComPtr<ID3D11Texture2D> output, staging;
	check(device->CreateTexture2D(&desc, nullptr, &output));
	ComPtr<ID3D11RenderTargetView> target;
	check(device->CreateRenderTargetView(output.Get(), nullptr, &target));
	ID3D11RenderTargetView *rt = target.Get(); context->OMSetRenderTargets(1, &rt, nullptr);
	desc.Usage = D3D11_USAGE_STAGING; desc.BindFlags = 0; desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	check(device->CreateTexture2D(&desc, nullptr, &staging));
	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	ComPtr<ID3D11SamplerState> sampler;
	check(device->CreateSamplerState(&samplerDesc, &sampler));
	ID3D11SamplerState *s = sampler.Get(); context->PSSetSamplers(0, 1, &s);
	D3D11_BUFFER_DESC bufferDesc{};
	bufferDesc.ByteWidth = 6 * 16; bufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
	ComPtr<ID3D11Buffer> constants;
	check(device->CreateBuffer(&bufferDesc, nullptr, &constants));
	ID3D11Buffer *cb = constants.Get(); context->PSSetConstantBuffers(0, 1, &cb);
	bool passed = true;
	for (unsigned scene = 0; scene < 3; ++scene)
	{
		std::vector<float> depths(size_t(W) * H);
		for (unsigned y = 0; y < H; ++y)
			for (unsigned x = 0; x < W; ++x)
			{
				// Empty export; sparse blocks including a thin near silhouette; dense sloped surface.
				const bool solid = scene == 2 || (scene == 1 && ((x > 800 && x < 1000 && y > 300 && y < 800) || x == 500));
				const float z = x == 500 ? 0.5f : 8.0f + float(x) / W * 30;
				depths[size_t(y) * W + x] = solid ? 0.05f * (2048.0f - z) / (z * (2048.0f - 0.05f)) : 0;
			}
		ComPtr<ID3D11Texture2D> depth;
		ComPtr<ID3D11ShaderResourceView> view;
		desc.Format = DXGI_FORMAT_R32_FLOAT; desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = D3D11_BIND_SHADER_RESOURCE; desc.CPUAccessFlags = 0;
		const D3D11_SUBRESOURCE_DATA initial{depths.data(), W * 4, 0};
		check(device->CreateTexture2D(&desc, &initial, &depth));
		check(device->CreateShaderResourceView(depth.Get(), nullptr, &view));
		ID3D11ShaderResourceView *srv = view.Get(); context->PSSetShaderResources(0, 1, &srv);
		for (unsigned pose = 0; pose < 3; ++pose)
		{
			const float a = 0.015f, c = std::cos(a), sn = std::sin(a);
			const float settings[6][4] = {{c,0,sn,0}, {0,1,0,0}, {-sn,0,c,0},
				{pose == 1 ? 0.03f : pose == 2 ? 0.00001f : 0.0f,0,0,0}, {0.7f,0.7f,float(W)/H,0}, {100,0,0,0}};
			context->UpdateSubresource(constants.Get(), 0, nullptr, settings, 0, 0);
			std::vector<Pixel> images[2];
			double medians[2]{};
			std::vector<double> times[2];
			// Alternate order and time batches, avoiding single-draw timer/clock noise.
			for (unsigned iteration = 0; iteration < 12; ++iteration)
			{
				for (unsigned order = 0; order < 2; ++order)
				{
					const unsigned variant = (iteration + order) % 2;
					context->PSSetShader(shaders[variant].Get(), nullptr, 0);
					ComPtr<ID3D11Query> disjoint, start, end;
					D3D11_QUERY_DESC q{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
					check(device->CreateQuery(&q, &disjoint)); q.Query = D3D11_QUERY_TIMESTAMP;
					check(device->CreateQuery(&q, &start)); check(device->CreateQuery(&q, &end));
					context->Begin(disjoint.Get()); context->End(start.Get());
					for (unsigned draw = 0; draw < 64; ++draw) context->Draw(3, 0);
					context->End(end.Get()); context->End(disjoint.Get()); context->Flush();
					D3D11_QUERY_DATA_TIMESTAMP_DISJOINT timing{};
					HRESULT ready;
					while ((ready = context->GetData(disjoint.Get(), &timing, sizeof(timing), 0)) == S_FALSE) Sleep(1);
					check(ready);
					UINT64 t0, t1;
					check(context->GetData(start.Get(), &t0, sizeof(t0), 0));
					check(context->GetData(end.Get(), &t1, sizeof(t1), 0));
					if (!timing.Disjoint && iteration >= 3) times[variant].push_back(double(t1 - t0) * 1000 / timing.Frequency / 64);
				}
			}
			for (unsigned variant = 0; variant < 2; ++variant)
			{
				if (times[variant].empty()) throw std::runtime_error("No valid GPU timestamps");
				std::sort(times[variant].begin(), times[variant].end());
				medians[variant] = times[variant][times[variant].size()/2];
				context->PSSetShader(shaders[variant].Get(), nullptr, 0);
				context->Draw(3, 0);
				context->CopyResource(staging.Get(), output.Get());
				D3D11_MAPPED_SUBRESOURCE map{};
				check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map));
				images[variant].resize(size_t(W) * H);
				for (unsigned y = 0; y < H; ++y)
					std::memcpy(images[variant].data() + size_t(y) * W, static_cast<const char *>(map.pData) + y * map.RowPitch, W * sizeof(Pixel));
				context->Unmap(staging.Get(), 0);
			}
			unsigned mismatches = 0; float maxUV = 0, maxDepth = 0;
			for (size_t i = 0; i < images[0].size(); ++i)
			{
				const auto &b = images[0][i], &o = images[1][i];
				if (b.hit != o.hit) ++mismatches;
				if (b.hit && o.hit)
				{
					maxUV = std::max(maxUV, std::max(std::abs(b.u-o.u)*W, std::abs(b.v-o.v)*H));
					maxDepth = std::max(maxDepth, std::abs(b.depth-o.depth));
				}
			}
			std::cout << "scene=" << scene << " pose=" << pose << " baseline_ms=" << medians[0]
				<< " optimized_ms=" << medians[1] << " hit_mismatch=" << mismatches
				<< " max_uv_pixels=" << maxUV << " max_depth_m=" << maxDepth << '\n';
			// Direct rotation may round differently; translated math must stay identical.
			passed &= mismatches == 0 && maxUV < 0.01f && maxDepth < 0.01f;
			if (pose != 0) passed &= maxUV == 0 && maxDepth == 0;
		}
	}
	return passed ? 0 : 2;
}
catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }

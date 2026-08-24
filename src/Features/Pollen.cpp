#include "Pollen.h"

#include "Features/WindField.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <string_view>

#define I18N_KEY_PREFIX "feature.pollen."

namespace
{
	// Hours either side of the sunrise/sunset boundary over which DayFactor eases smoothly instead
	// of stepping -- same window Fireflies::ComputeNightFactor() uses, so the two fade in exact
	// lockstep with each other across dusk/dawn.
	constexpr float kDuskDawnFadeHours = 1.0f;

	// How many random candidate points RescanGrassAnchors() tests per call -- see
	// Fireflies.cpp's identical constant for the full rationale.
	constexpr int kGrassAnchorCandidatesPerScan = 12;
	constexpr float kGrassAnchorRescanIntervalSeconds = 0.3f;

	// Same fern/shrub/ivy exclusion Fireflies.cpp uses -- see that file's comment for why
	// RE::TESGrass alone isn't a reliable "is this real grass" signal.
	constexpr std::array<std::string_view, 3> kFernModelSubstrings = { "fern", "shrub", "ivy" };

	bool HasNonFernGrass(RE::TESLandTexture* a_landTexture)
	{
		for (auto grass : a_landTexture->textureGrassList) {
			if (!grass)
				continue;
			const char* model = grass->GetModel();
			if (!model)
				continue;
			std::string lower{ model };
			std::transform(lower.begin(), lower.end(), lower.begin(),
				[](unsigned char c) { return (char)std::tolower(c); });
			bool isFern = false;
			for (auto needle : kFernModelSubstrings) {
				if (lower.find(needle) != std::string_view::npos) {
					isFern = true;
					break;
				}
			}
			if (!isFern)
				return true;
		}
		return false;
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Pollen::Settings,
	EnablePollen,
	GlowSize,
	Brightness,
	SpawnRadius,
	ActiveParticleCount,
	NightDensityFraction)

void Pollen::DrawSettings()
{
	if (ImGui::TreeNodeEx(T(TKEY("pollen"), "Pollen"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox(T(TKEY("enable"), "Enable Pollen"), (bool*)&settings.EnablePollen);
		ImGui::SliderInt(T(TKEY("active_count"), "Anzahl (Tages-Dichte)"), &settings.ActiveParticleCount, 0, (int)kNumParticles);
		ImGui::SliderFloat(T(TKEY("night_fraction"), "Nacht-Anteil"), &settings.NightDensityFraction, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("glow_size"), "Größe"), &settings.GlowSize, 0.1f, 5.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("brightness"), "Helligkeit"), &settings.Brightness, 0.1f, 5.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("spawn_radius"), "Such-Radius (Gras)"), &settings.SpawnRadius, 500.0f, 10000.0f, "%.0f");
		ImGui::Text("Day factor: %.2f", ComputeDayFactor());
		ImGui::Text("Grass anchors: %d", (int)grassAnchors.size());
		ImGui::TreePop();
	}
}

void Pollen::LoadSettings(json& o_json)
{
	settings = o_json;
}

void Pollen::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Pollen::RestoreDefaultSettings()
{
	settings = {};
}

float Pollen::ComputeDayFactor()
{
	auto sky = globals::game::sky;
	if (!sky || !sky->currentClimate)
		return 0.0f;

	const auto& timing = sky->currentClimate->timing;
	const float hour = sky->currentGameHour;
	const float sunriseBegin = timing.sunrise.begin / 6.0f;
	const float sunsetEnd = timing.sunset.end / 6.0f;

	// Complementary to Fireflies::ComputeNightFactor()'s sunBelowHorizon check -- same source
	// data, inverted condition, same smoothstep-eased dusk/dawn window, so the two factors sum to
	// 1 (approximately -- both ease across the same window, so they cross at 0.5 partway through
	// dusk/dawn rather than summing exactly, which is the intended smooth handoff).
	bool sunAboveHorizon = hour < sunsetEnd && hour >= sunriseBegin;
	if (!sunAboveHorizon)
		return 0.0f;

	auto hoursSince = [](float from, float to) {
		float d = to - from;
		return d < 0.0f ? d + 24.0f : d;
	};
	float sinceSunrise = hoursSince(sunriseBegin, hour);
	float untilSunset = hoursSince(hour, sunsetEnd);

	float fadeIn = kDuskDawnFadeHours > 0.0f ? std::clamp(sinceSunrise / kDuskDawnFadeHours, 0.0f, 1.0f) : 1.0f;
	float fadeOut = kDuskDawnFadeHours > 0.0f ? std::clamp(untilSunset / kDuskDawnFadeHours, 0.0f, 1.0f) : 1.0f;
	float factor = std::min(fadeIn, fadeOut);
	return factor * factor * (3.0f - 2.0f * factor);
}

void Pollen::RescanGrassAnchors()
{
	auto player = globals::game::player;
	auto tes = globals::game::tes;
	if (!player || !tes)
		return;

	// Same cellLand-loaded guard as Fireflies::RescanGrassAnchors() -- see that file's comment on
	// why cellLand, not TESObjectCELL::IsAttached(), is the right check here.
	auto playerCell = player->GetParentCell();
	if (!playerCell || !playerCell->GetRuntimeData().cellLand)
		return;

	auto playerPos = player->GetPosition();

	if (grassAnchors.capacity() < kMaxGrassAnchors)
		grassAnchors.reserve(kMaxGrassAnchors);

	auto randUnit = []() { return static_cast<float>(std::rand()) / static_cast<float>(RAND_MAX); };

	for (int i = 0; i < kGrassAnchorCandidatesPerScan; i++) {
		float angle = randUnit() * 6.28318530718f;
		float radius = std::sqrt(randUnit()) * settings.SpawnRadius;

		RE::NiPoint3 candidate{
			playerPos.x + std::cos(angle) * radius,
			playerPos.y + std::sin(angle) * radius,
			playerPos.z
		};

		auto cell = tes->GetCell(candidate);
		if (!cell || !cell->GetRuntimeData().cellLand)
			continue;

		auto landTexture = tes->GetLandTexture(candidate);
		if (!landTexture || !HasNonFernGrass(landTexture))
			continue;

		float height = 0.0f;
		if (!tes->GetLandHeight(candidate, height))
			continue;

		candidate.z = height;

		GrassAnchor anchor{ candidate };
		if (grassAnchors.size() < kMaxGrassAnchors) {
			grassAnchors.push_back(anchor);
		} else {
			grassAnchors[nextGrassAnchorSlot] = anchor;
			nextGrassAnchorSlot = (nextGrassAnchorSlot + 1) % kMaxGrassAnchors;
		}
	}
}

void Pollen::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>());
	renderParams = new ConstantBuffer(ConstantBufferDesc<RenderParams>());

	eastl::vector<Particle> zeroed(kNumParticles);

	D3D11_SUBRESOURCE_DATA initData{};
	initData.pSysMem = zeroed.data();

	D3D11_BUFFER_DESC sbDesc{};
	sbDesc.Usage = D3D11_USAGE_DEFAULT;
	sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	sbDesc.StructureByteStride = sizeof(Particle);
	sbDesc.ByteWidth = sizeof(Particle) * kNumParticles;
	particleBuffer = eastl::make_unique<Buffer>(sbDesc, &initData, "Pollen::Particles");

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_UNKNOWN;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
	srvDesc.Buffer.FirstElement = 0;
	srvDesc.Buffer.NumElements = kNumParticles;
	particleBuffer->CreateSRV(srvDesc);

	D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc{};
	uavDesc.Format = DXGI_FORMAT_UNKNOWN;
	uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
	uavDesc.Buffer.FirstElement = 0;
	uavDesc.Buffer.NumElements = kNumParticles;
	particleBuffer->CreateUAV(uavDesc);

	{
		D3D11_BUFFER_DESC anchorSbDesc{};
		anchorSbDesc.Usage = D3D11_USAGE_DYNAMIC;
		anchorSbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		anchorSbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		anchorSbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		anchorSbDesc.StructureByteStride = sizeof(GrassAnchorPacked);
		anchorSbDesc.ByteWidth = sizeof(GrassAnchorPacked) * kMaxGrassAnchors;
		grassAnchorBuffer = eastl::make_unique<Buffer>(anchorSbDesc, nullptr, "Pollen::GrassAnchors");

		D3D11_SHADER_RESOURCE_VIEW_DESC anchorSrvDesc{};
		anchorSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
		anchorSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		anchorSrvDesc.Buffer.FirstElement = 0;
		anchorSrvDesc.Buffer.NumElements = kMaxGrassAnchors;
		grassAnchorBuffer->CreateSRV(anchorSrvDesc);
	}
}

void Pollen::ClearShaderCache()
{
	if (pollenUpdateCS)
		pollenUpdateCS->Release();
	pollenUpdateCS = nullptr;

	if (pollenVertexShader)
		pollenVertexShader->Release();
	pollenVertexShader = nullptr;

	if (pollenPixelShader)
		pollenPixelShader->Release();
	pollenPixelShader = nullptr;
}

ID3D11VertexShader* Pollen::GetPollenVertexShader()
{
	if (!pollenVertexShader) {
		logger::debug("Compiling PollenVS");
		pollenVertexShader = static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\Pollen\\PollenVS.hlsl", {}, "vs_5_0"));
	}
	return pollenVertexShader;
}

ID3D11PixelShader* Pollen::GetPollenPixelShader()
{
	if (!pollenPixelShader) {
		logger::debug("Compiling PollenPS");
		pollenPixelShader = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Pollen\\PollenPS.hlsl", {}, "ps_5_0"));
	}
	return pollenPixelShader;
}

ID3D11ComputeShader* Pollen::GetPollenUpdateCS()
{
	if (!pollenUpdateCS) {
		logger::debug("Compiling PollenUpdateCS");
		pollenUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Pollen\\PollenUpdateCS.hlsl", {}, "cs_5_0"));
	}
	return pollenUpdateCS;
}

void Pollen::UpdateParticles()
{
	auto context = globals::d3d::context;

	eastl::vector<GrassAnchorPacked> packedAnchors(kMaxGrassAnchors);
	size_t liveCount = std::min(grassAnchors.size(), (size_t)kMaxGrassAnchors);
	for (size_t i = 0; i < liveCount; i++) {
		const auto& pos = grassAnchors[i].position;
		packedAnchors[i].position = float3(pos.x, pos.y, pos.z);
	}

	{
		D3D11_MAPPED_SUBRESOURCE mapped;
		DX::ThrowIfFailed(context->Map(grassAnchorBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		memcpy(mapped.pData, packedAnchors.data(), sizeof(GrassAnchorPacked) * kMaxGrassAnchors);
		context->Unmap(grassAnchorBuffer->resource.get(), 0);
	}

	PerFrame perFrameData{};
	perFrameData.Time = accumulatedTime;
	perFrameData.DeltaTime = *globals::game::deltaTime;
	if (auto calendar = RE::Calendar::GetSingleton())
		perFrameData.GameHoursPassed = calendar->GetHoursPassed();
	perFrameData.AnchorCount = (uint32_t)liveCount;

	// Density scales continuously with day/night instead of gating on/off -- see
	// Settings::NightDensityFraction. Computed here (not in the shader) so the live slider and
	// the day/night math stay simple, plain C++ rather than duplicated in HLSL.
	float dayFactor = Util::IsInterior() ? 0.0f : ComputeDayFactor();
	float densityFraction = std::lerp(settings.NightDensityFraction, 1.0f, dayFactor);
	int32_t clampedActive = std::clamp(settings.ActiveParticleCount, 0, (int32_t)kNumParticles);
	perFrameData.ActiveCount = (uint32_t)std::clamp((int32_t)(clampedActive * densityFraction), 0, (int32_t)kNumParticles);
	perFrame->Update(perFrameData);

	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->CSSetConstantBuffers(0, 1, buffers);

	ID3D11ShaderResourceView* srvs[] = { grassAnchorBuffer->srv.get() };
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

	// Same wind gust texture RunGrass.hlsl's grass and PineNeedleUpdateCS.hlsl's needles read
	// (bound at the same t101 slot WindField.hlsli hardcodes) -- left unbound if WindField isn't
	// loaded/enabled, which reads back 0 (no wind), a safe fallback.
	auto& windField = globals::features::windField;
	if (windField.loaded && windField.windFieldTexture) {
		ID3D11ShaderResourceView* windSrvs[] = { windField.windFieldTexture->srv.get() };
		context->CSSetShaderResources(101, ARRAYSIZE(windSrvs), windSrvs);
	}

	ID3D11UnorderedAccessView* uavs[] = { particleBuffer->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(GetPollenUpdateCS(), nullptr, 0);
	globals::profiler->BeginPass("Pollen::ParticleUpdate");
	context->Dispatch((kNumParticles + 63) / 64, 1, 1);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11ShaderResourceView* null_srvs[1] = { nullptr };
	context->CSSetShaderResources(0, 1, null_srvs);
	context->CSSetShaderResources(101, 1, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[1] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
}

void Pollen::Draw()
{
	if (!settings.EnablePollen)
		return;

	if (Util::IsInterior())
		return;

	if (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return;

	auto vs = GetPollenVertexShader();
	auto ps = GetPollenPixelShader();
	if (!vs || !ps)
		return;

	auto device = globals::d3d::device;
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;

	if (!additiveBlendState) {
		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &additiveBlendState));
		Util::SetResourceName(additiveBlendState, "Pollen::AdditiveBlendState");
	}

	if (!depthTestNoWriteState) {
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = TRUE;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		desc.StencilEnable = FALSE;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&desc, &depthTestNoWriteState));
		Util::SetResourceName(depthTestNoWriteState, "Pollen::DepthTestNoWriteState");
	}

	if (!cullNoneRasterizerState) {
		D3D11_RASTERIZER_DESC desc{};
		desc.FillMode = D3D11_FILL_SOLID;
		desc.CullMode = D3D11_CULL_NONE;
		desc.DepthClipEnable = TRUE;
		DX::ThrowIfFailed(device->CreateRasterizerState(&desc, &cullNoneRasterizerState));
		Util::SetResourceName(cullNoneRasterizerState, "Pollen::CullNoneRasterizerState");
	}

	winrt::com_ptr<ID3D11InputLayout> prevInputLayout;
	D3D11_PRIMITIVE_TOPOLOGY prevTopology;
	winrt::com_ptr<ID3D11VertexShader> prevVS;
	winrt::com_ptr<ID3D11ShaderResourceView> prevVSSrv0;
	winrt::com_ptr<ID3D11Buffer> prevVSCb0;
	winrt::com_ptr<ID3D11PixelShader> prevPS;
	winrt::com_ptr<ID3D11RasterizerState> prevRS;
	UINT prevNumViewports = 1;
	D3D11_VIEWPORT prevViewport{};
	winrt::com_ptr<ID3D11RenderTargetView> prevRTVs[1];
	winrt::com_ptr<ID3D11DepthStencilView> prevDSV;
	winrt::com_ptr<ID3D11BlendState> prevBlendState;
	FLOAT prevBlendFactor[4];
	UINT prevSampleMask;
	winrt::com_ptr<ID3D11DepthStencilState> prevDepthStencilState;
	UINT prevStencilRef;

	context->IAGetInputLayout(prevInputLayout.put());
	context->IAGetPrimitiveTopology(&prevTopology);
	context->VSGetShader(prevVS.put(), nullptr, nullptr);
	context->VSGetShaderResources(0, 1, prevVSSrv0.put());
	context->VSGetConstantBuffers(0, 1, prevVSCb0.put());
	context->PSGetShader(prevPS.put(), nullptr, nullptr);
	context->RSGetState(prevRS.put());
	context->RSGetViewports(&prevNumViewports, &prevViewport);
	ID3D11RenderTargetView* prevRTVsRaw[1] = { nullptr };
	context->OMGetRenderTargets(1, prevRTVsRaw, prevDSV.put());
	prevRTVs[0].attach(prevRTVsRaw[0]);
	context->OMGetBlendState(prevBlendState.put(), prevBlendFactor, &prevSampleMask);
	context->OMGetDepthStencilState(prevDepthStencilState.put(), &prevStencilRef);

	auto& mainRT = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	ID3D11RenderTargetView* rtvs[1] = { mainRT.RTV };
	context->OMSetRenderTargets(1, rtvs, mainDepth.views[0]);

	float blendFactor[4] = { 0, 0, 0, 0 };
	context->OMSetBlendState(additiveBlendState, blendFactor, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthTestNoWriteState, 0);
	context->RSSetState(cullNoneRasterizerState);

	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	RenderParams renderParamsData{};
	renderParamsData.Time = accumulatedTime;
	renderParamsData.GlowSize = settings.GlowSize;
	renderParamsData.Brightness = settings.Brightness;
	renderParams->Update(renderParamsData);

	context->VSSetShader(vs, nullptr, 0);
	ID3D11ShaderResourceView* srvs[] = { particleBuffer->srv.get() };
	context->VSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
	ID3D11Buffer* vsCbs[] = { renderParams->CB() };
	context->VSSetConstantBuffers(0, ARRAYSIZE(vsCbs), vsCbs);

	context->PSSetShader(ps, nullptr, 0);

	globals::profiler->BeginPass("Pollen::Draw");
	context->DrawInstanced(6, kNumParticles, 0, 0);
	globals::profiler->EndPass();

	ID3D11ShaderResourceView* nullSrvs[1] = { nullptr };
	context->VSSetShaderResources(0, 1, nullSrvs);

	context->IASetInputLayout(prevInputLayout.get());
	context->IASetPrimitiveTopology(prevTopology);
	context->VSSetShader(prevVS.get(), nullptr, 0);
	ID3D11ShaderResourceView* restoreVSSrv0[1] = { prevVSSrv0.get() };
	context->VSSetShaderResources(0, 1, restoreVSSrv0);
	ID3D11Buffer* restoreVSCb0[1] = { prevVSCb0.get() };
	context->VSSetConstantBuffers(0, 1, restoreVSCb0);
	context->PSSetShader(prevPS.get(), nullptr, 0);
	context->RSSetState(prevRS.get());
	if (prevNumViewports > 0)
		context->RSSetViewports(prevNumViewports, &prevViewport);
	ID3D11RenderTargetView* restoreRTVs[1] = { prevRTVs[0].get() };
	context->OMSetRenderTargets(1, restoreRTVs, prevDSV.get());
	context->OMSetBlendState(prevBlendState.get(), prevBlendFactor, prevSampleMask);
	context->OMSetDepthStencilState(prevDepthStencilState.get(), prevStencilRef);
}

void Pollen::Prepass()
{
	if (!settings.EnablePollen)
		return;

	static std::chrono::steady_clock::time_point lastAnchorScan{};
	auto now = std::chrono::steady_clock::now();
	bool firstRun = lastAnchorScan.time_since_epoch().count() == 0;
	if (firstRun || std::chrono::duration<float>(now - lastAnchorScan).count() >= kGrassAnchorRescanIntervalSeconds) {
		lastAnchorScan = now;
		RescanGrassAnchors();
	}

	accumulatedTime += *globals::game::deltaTime;
	UpdateParticles();
}

#undef I18N_KEY_PREFIX

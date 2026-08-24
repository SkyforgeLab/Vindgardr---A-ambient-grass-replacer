#include "Fireflies.h"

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

#define I18N_KEY_PREFIX "feature.fireflies."

namespace
{
	// Hours either side of the sunrise/sunset boundary over which NightFactor eases smoothly
	// instead of stepping, so fireflies fade in/out gracefully at dusk/dawn rather than popping.
	constexpr float kDuskDawnFadeHours = 1.0f;
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	Fireflies::Settings,
	EnableFireflies,
	GlowSize,
	Brightness,
	SpawnRadius,
	ActiveFireflyCount)

void Fireflies::DrawSettings()
{
	if (ImGui::TreeNodeEx(T(TKEY("fireflies"), "Fireflies"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox(T(TKEY("enable"), "Enable Fireflies"), (bool*)&settings.EnableFireflies);
		ImGui::SliderInt(T(TKEY("active_count"), "Anzahl (Dichte)"), &settings.ActiveFireflyCount, 0, (int)kNumParticles);
		ImGui::SliderFloat(T(TKEY("glow_size"), "Leuchtgröße"), &settings.GlowSize, 0.5f, 15.0f, "%.1f");
		ImGui::SliderFloat(T(TKEY("brightness"), "Helligkeit"), &settings.Brightness, 0.1f, 5.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("spawn_radius"), "Such-Radius (Gras)"), &settings.SpawnRadius, 500.0f, 10000.0f, "%.0f");
		ImGui::Text("Night factor: %.2f", ComputeNightFactor());
		ImGui::Text("Grass anchors: %d", (int)grassAnchors.size());
		ImGui::TreePop();
	}
}

void Fireflies::LoadSettings(json& o_json)
{
	settings = o_json;
}

void Fireflies::SaveSettings(json& o_json)
{
	o_json = settings;
}

void Fireflies::RestoreDefaultSettings()
{
	settings = {};
}

float Fireflies::ComputeNightFactor()
{
	auto sky = globals::game::sky;
	if (!sky || !sky->currentClimate)
		return 0.0f;

	const auto& timing = sky->currentClimate->timing;
	const float hour = sky->currentGameHour;
	const float sunriseBegin = timing.sunrise.begin / 6.0f;
	const float sunsetEnd = timing.sunset.end / 6.0f;

	// Same boolean SkySync::Update computes (that field is private to SkySync, so re-derived here
	// independently from the same RE::Sky/RE::TESClimate data), turned into a continuous factor
	// smoothstep-eased across kDuskDawnFadeHours on either side of the sunrise/sunset boundary --
	// see the header comment on why a hard bool would look like a pop.
	bool sunBelowHorizon = hour >= sunsetEnd || hour < sunriseBegin;
	if (!sunBelowHorizon)
		return 0.0f;

	// Hours elapsed since the sun went down (wrapping across midnight), and hours remaining until
	// it comes back up -- the smaller of the two eases the factor in near dusk and back out near
	// dawn, while the whole middle of the night stays flat at 1.
	auto hoursSince = [](float from, float to) {
		float d = to - from;
		return d < 0.0f ? d + 24.0f : d;
	};
	float sinceSunset = hoursSince(sunsetEnd, hour >= sunsetEnd ? hour : hour + 24.0f);
	float untilSunrise = hoursSince(hour, sunriseBegin);

	float fadeIn = kDuskDawnFadeHours > 0.0f ? std::clamp(sinceSunset / kDuskDawnFadeHours, 0.0f, 1.0f) : 1.0f;
	float fadeOut = kDuskDawnFadeHours > 0.0f ? std::clamp(untilSunrise / kDuskDawnFadeHours, 0.0f, 1.0f) : 1.0f;
	float factor = std::min(fadeIn, fadeOut);
	// smoothstep ease instead of the raw linear ramp.
	return factor * factor * (3.0f - 2.0f * factor);
}

namespace
{
	// How many random candidate points RescanGrassAnchors() tests per call -- kept small since
	// this runs on a TTL, not once: the ring buffer fills up gradually over a handful of calls
	// rather than needing one expensive burst. Raised alongside kMaxGrassAnchors' increase to 512
	// so the larger cache still fills up in a reasonable time.
	constexpr int kGrassAnchorCandidatesPerScan = 16;
	// Same TTL-gated-refresh idiom as PineNeedles::kRescanIntervalSeconds, just faster (0.3s vs
	// 1.5s) since each call only tests a handful of cheap candidates rather than scanning the
	// whole loaded reference list.
	constexpr float kGrassAnchorRescanIntervalSeconds = 0.3f;

	// Substrings matched case-insensitively against a TESGrass entry's model path to identify
	// fern/shrub-type ground clutter, as opposed to actual grass blades. RE::TESGrass is a
	// generic "ground clutter" record type -- Skyrim implements ferns, ivy, and similar shrub
	// clutter through the same grass-scatter system as real grass blades, so textureGrassList
	// being non-empty only tells us "something spawns here," not specifically "real grass blades
	// spawn here." A land texture whose grass list is fern-only (a common forest-floor texture
	// pairing) got picked as often as real grass-blade textures before this filter, which is why
	// fireflies were clustering on ferns instead of the user's own grass mesh replacer.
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

void Fireflies::RescanGrassAnchors()
{
	auto player = globals::game::player;
	auto tes = globals::game::tes;
	if (!player || !tes)
		return;

	// Extra safety on top of the per-candidate cellLand check below: if the player's own current
	// cell doesn't have land data loaded yet (e.g. immediately after a loading screen, before the
	// surrounding cell grid has finished populating), don't even start probing candidates this
	// call -- there's a real chance any candidate lands somewhere land data isn't ready.
	//
	// (Deliberately checking cellLand != nullptr here, not TESObjectCELL::IsAttached() -- an
	// earlier version of this used IsAttached() and it turned out to be far too restrictive
	// during normal outdoor gameplay, silently starving the whole anchor cache to zero and making
	// every firefly disappear. cellLand checks the actual prerequisite these land queries need --
	// that this cell's terrain data is loaded -- directly.)
	auto playerCell = player->GetParentCell();
	if (!playerCell || !playerCell->GetRuntimeData().cellLand)
		return;

	auto playerPos = player->GetPosition();

	if (grassAnchors.capacity() < kMaxGrassAnchors)
		grassAnchors.reserve(kMaxGrassAnchors);

	auto randUnit = []() { return static_cast<float>(std::rand()) / static_cast<float>(RAND_MAX); };

	for (int i = 0; i < kGrassAnchorCandidatesPerScan; i++) {
		float angle = randUnit() * 6.28318530718f;
		// sqrt() so candidates sample uniformly over the disk *area*, not clumped near the player.
		float radius = std::sqrt(randUnit()) * settings.SpawnRadius;

		RE::NiPoint3 candidate{
			playerPos.x + std::cos(angle) * radius,
			playerPos.y + std::sin(angle) * radius,
			playerPos.z
		};

		// TES::GetLandTexture/GetLandHeight call directly into the game's own native land-lookup
		// code with no defensive null-checking on CommonLibSSE's side -- calling them at a
		// position whose cell has no land data loaded yet (e.g. near the edge of the currently-
		// loaded grid) can crash the game outright rather than failing gracefully. Checking
		// cellLand directly is the precise prerequisite these calls need.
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

void Fireflies::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>());
	renderParams = new ConstantBuffer(ConstantBufferDesc<RenderParams>());

	// Default-constructed Particle{} zero-inits every member -- age == 0 == lifetime means
	// age >= lifetime is already true, so every slot naturally respawns on its own first sim step
	// instead of needing a separate GPU init pass. Same idiom as PineNeedles::SetupResources().
	eastl::vector<Particle> zeroed(kNumParticles);

	D3D11_SUBRESOURCE_DATA initData{};
	initData.pSysMem = zeroed.data();

	D3D11_BUFFER_DESC sbDesc{};
	sbDesc.Usage = D3D11_USAGE_DEFAULT;
	sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
	sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
	sbDesc.StructureByteStride = sizeof(Particle);
	sbDesc.ByteWidth = sizeof(Particle) * kNumParticles;
	particleBuffer = eastl::make_unique<Buffer>(sbDesc, &initData, "Fireflies::Particles");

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
		grassAnchorBuffer = eastl::make_unique<Buffer>(anchorSbDesc, nullptr, "Fireflies::GrassAnchors");

		D3D11_SHADER_RESOURCE_VIEW_DESC anchorSrvDesc{};
		anchorSrvDesc.Format = DXGI_FORMAT_UNKNOWN;
		anchorSrvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		anchorSrvDesc.Buffer.FirstElement = 0;
		anchorSrvDesc.Buffer.NumElements = kMaxGrassAnchors;
		grassAnchorBuffer->CreateSRV(anchorSrvDesc);
	}
}

void Fireflies::ClearShaderCache()
{
	if (fireflyUpdateCS)
		fireflyUpdateCS->Release();
	fireflyUpdateCS = nullptr;

	if (fireflyVertexShader)
		fireflyVertexShader->Release();
	fireflyVertexShader = nullptr;

	if (fireflyPixelShader)
		fireflyPixelShader->Release();
	fireflyPixelShader = nullptr;
}

ID3D11VertexShader* Fireflies::GetFireflyVertexShader()
{
	if (!fireflyVertexShader) {
		logger::debug("Compiling FireflyVS");
		fireflyVertexShader = static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\Fireflies\\FireflyVS.hlsl", {}, "vs_5_0"));
	}
	return fireflyVertexShader;
}

ID3D11PixelShader* Fireflies::GetFireflyPixelShader()
{
	if (!fireflyPixelShader) {
		logger::debug("Compiling FireflyPS");
		fireflyPixelShader = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\Fireflies\\FireflyPS.hlsl", {}, "ps_5_0"));
	}
	return fireflyPixelShader;
}

ID3D11ComputeShader* Fireflies::GetFireflyUpdateCS()
{
	if (!fireflyUpdateCS) {
		logger::debug("Compiling FireflyUpdateCS");
		fireflyUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\Fireflies\\FireflyUpdateCS.hlsl", {}, "cs_5_0"));
	}
	return fireflyUpdateCS;
}

void Fireflies::UpdateParticles()
{
	auto context = globals::d3d::context;

	// Fixed-size upload (kMaxGrassAnchors slots) regardless of how many anchors are actually
	// live -- PerFrame::AnchorCount below is what tells the compute shader how many entries to
	// treat as valid, not the buffer size, same pattern PineNeedles::emitterBuffer/EmitterCount
	// already uses.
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
	perFrameData.NightFactor = Util::IsInterior() ? 0.0f : ComputeNightFactor();
	perFrameData.AnchorCount = (uint32_t)liveCount;
	perFrameData.ActiveCount = (uint32_t)std::clamp(settings.ActiveFireflyCount, 0, (int32_t)kNumParticles);
	perFrame->Update(perFrameData);

	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->CSSetConstantBuffers(0, 1, buffers);

	ID3D11ShaderResourceView* srvs[] = { grassAnchorBuffer->srv.get() };
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

	ID3D11UnorderedAccessView* uavs[] = { particleBuffer->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(GetFireflyUpdateCS(), nullptr, 0);
	globals::profiler->BeginPass("Fireflies::ParticleUpdate");
	context->Dispatch((kNumParticles + 63) / 64, 1, 1);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11ShaderResourceView* null_srvs[1] = { nullptr };
	context->CSSetShaderResources(0, 1, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[1] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);
}

void Fireflies::Draw()
{
	if (!settings.EnableFireflies)
		return;

	if (Util::IsInterior())
		return;

	// Same reflection-cubemap-capture skip as PineNeedles::Draw() -- see that function's comment.
	if (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return;

	auto vs = GetFireflyVertexShader();
	auto ps = GetFireflyPixelShader();
	if (!vs || !ps)
		return;

	auto device = globals::d3d::device;
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;

	if (!additiveBlendState) {
		// Additive, not alpha blend: a glow should only ever brighten what's behind it.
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
		Util::SetResourceName(additiveBlendState, "Fireflies::AdditiveBlendState");
	}

	if (!depthTestNoWriteState) {
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = TRUE;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		desc.StencilEnable = FALSE;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&desc, &depthTestNoWriteState));
		Util::SetResourceName(depthTestNoWriteState, "Fireflies::DepthTestNoWriteState");
	}

	if (!cullNoneRasterizerState) {
		D3D11_RASTERIZER_DESC desc{};
		desc.FillMode = D3D11_FILL_SOLID;
		desc.CullMode = D3D11_CULL_NONE;
		desc.DepthClipEnable = TRUE;
		DX::ThrowIfFailed(device->CreateRasterizerState(&desc, &cullNoneRasterizerState));
		Util::SetResourceName(cullNoneRasterizerState, "Fireflies::CullNoneRasterizerState");
	}

	// Save only the state this draw call actually touches -- same discipline as
	// PineNeedles::Draw().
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

	globals::profiler->BeginPass("Fireflies::Draw");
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

void Fireflies::Prepass()
{
	if (!settings.EnableFireflies)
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

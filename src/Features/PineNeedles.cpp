#include "PineNeedles.h"

#include "Features/WindField.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"
#include "Utils/Game.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <stb_image.h>
#include <string>

#define I18N_KEY_PREFIX "feature.pine_needles."

namespace
{
	constexpr float kEmitterSearchRadius = 6000.0f;
	constexpr float kRescanIntervalSeconds = 1.5f;

	// Matched case-insensitively against a tree reference's model path (e.g.
	// "trees\treepineforest01.nif") to identify pine/conifer trees specifically, as opposed to
	// deciduous trees (maple, aspen/gold aspen in the Rift) or dead/leafless trees -- none of
	// which should spawn pine needles.
	//
	// NOT YET VERIFIED against the live Data\Meshes\Trees folder or an in-game GetBaseObject
	// check -- see the plan's Phase 1 open item. Logged sample model paths below exist so this
	// can be checked against real game data before Phase 3 (visible rendering) begins.
	constexpr std::array<std::string_view, 2> kPineModelSubstrings = { "pine", "fir" };

	bool IsPineModel(std::string_view modelPath)
	{
		std::string lower{ modelPath };
		std::transform(lower.begin(), lower.end(), lower.begin(),
			[](unsigned char c) { return (char)std::tolower(c); });
		for (auto needle : kPineModelSubstrings) {
			if (lower.find(needle) != std::string_view::npos)
				return true;
		}
		return false;
	}
}

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	PineNeedles::Settings,
	EnablePineNeedles,
	NeedleHalfLength,
	NeedleHalfWidth,
	NeedleTransparency,
	NeedleAlphaLow,
	NeedleAlphaHigh,
	NeedleLightFloor,
	NeedleBacklightIntensity)

void PineNeedles::DrawSettings()
{
	if (ImGui::TreeNodeEx(T(TKEY("pine_needles"), "Pine Needles"), ImGuiTreeNodeFlags_DefaultOpen)) {
		ImGui::Checkbox(T(TKEY("enable"), "Enable Pine Needles"), (bool*)&settings.EnablePineNeedles);
		ImGui::SliderFloat(T(TKEY("half_length"), "Halbe Länge"), &settings.NeedleHalfLength, 0.5f, 20.0f, "%.1f");
		ImGui::SliderFloat(T(TKEY("half_width"), "Halbe Breite"), &settings.NeedleHalfWidth, 0.05f, 5.0f, "%.2f");
		ImGui::SliderFloat(T(TKEY("transparency"), "Transparenz"), &settings.NeedleTransparency, 0.0f, 1.0f, "%.2f");
		ImGui::Separator();
		ImGui::TextWrapped("Alpha-Zuschnitt: Quellalpha unter 'niedrig' wird durchsichtig, über 'hoch' voll deckend.");
		ImGui::SliderFloat("Alpha niedrig", &settings.NeedleAlphaLow, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Alpha hoch", &settings.NeedleAlphaHigh, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Beleuchtungs-Boden", &settings.NeedleLightFloor, 0.0f, 1.0f, "%.2f");
		ImGui::SliderFloat("Gegenlicht-Stärke", &settings.NeedleBacklightIntensity, 0.0f, 2.0f, "%.2f");
		ImGui::Text("Nearby pine tree emitters: %d", (int)emitters.size());
		ImGui::Separator();
		ImGui::Checkbox("[DEBUG] Giant static needle at player", &debugGiantNeedle);
		ImGui::TextWrapped("Temporary color-check tool: pins one huge, motionless needle ~80 units above you so you can inspect its actual color up close.");
		ImGui::TreePop();
	}
}

void PineNeedles::LoadSettings(json& o_json)
{
	settings = o_json;
}

void PineNeedles::SaveSettings(json& o_json)
{
	o_json = settings;
}

void PineNeedles::RestoreDefaultSettings()
{
	settings = {};
}

void PineNeedles::RescanEmitters()
{
	auto player = globals::game::player;
	auto tes = globals::game::tes;
	if (!player || !tes)
		return;

	eastl::vector<Emitter> found;
	eastl::vector<std::string> sampleModelPaths;

	tes->ForEachReferenceInRange(player, kEmitterSearchRadius, [&](RE::TESObjectREFR* refr) -> RE::BSContainer::ForEachResult {
		if (!refr || refr->IsDisabled() || refr->IsDeleted() || !refr->Is3DLoaded())
			return RE::BSContainer::ForEachResult::kContinue;

		auto base = refr->GetBaseObject();
		if (!base)
			return RE::BSContainer::ForEachResult::kContinue;

		auto tree = base->As<RE::TESObjectTREE>();
		if (!tree)
			return RE::BSContainer::ForEachResult::kContinue;

		const char* model = tree->GetModel();
		if (!model || !IsPineModel(model))
			return RE::BSContainer::ForEachResult::kContinue;

		if (sampleModelPaths.size() < 5)
			sampleModelPaths.push_back(model);

		auto pos = refr->GetPosition();
		float sqDistance = player->GetPosition().GetSquaredDistance(pos);
		found.push_back({ pos, sqDistance });

		return RE::BSContainer::ForEachResult::kContinue;
	});

	std::sort(found.begin(), found.end(), [](const Emitter& a, const Emitter& b) {
		return a.sqDistance < b.sqDistance;
	});
	if (found.size() > kMaxEmitters)
		found.resize(kMaxEmitters);
	// (kMaxEmitters here is PineNeedles::kMaxEmitters -- also the GPU emitter buffer's fixed
	// slot count, see UpdateParticles.)

	emitters = std::move(found);

	// info, not debug: this is the Phase 1 verification checkpoint (does emitter discovery
	// correctly find zero trees away from forests?) and default LogLevel is Info, not Debug.
	logger::info("[PINE NEEDLES] Rescanned: {} pine tree emitter(s) within {} units of player", emitters.size(), kEmitterSearchRadius);
	for (const auto& path : sampleModelPaths)
		logger::info("[PINE NEEDLES]   matched model: {}", path);
}

bool PineNeedles::LoadNeedleTextures()
{
	auto device = globals::d3d::device;
	auto context = globals::d3d::context;

	static constexpr int kVariantCount = 4;
	static constexpr int kAtlasCols = 2;
	static constexpr int kAtlasRows = 2;
	static constexpr const char* kPaths[kVariantCount] = {
		"Data\\Shaders\\PineNeedles\\pineneedle1.png",
		"Data\\Shaders\\PineNeedles\\pineneedle2.png",
		"Data\\Shaders\\PineNeedles\\pineneedle3.png",
		"Data\\Shaders\\PineNeedles\\pineneedle4.png",
	};

	int tileWidth = 0, tileHeight = 0;
	unsigned char* pixels[kVariantCount] = {};
	for (int i = 0; i < kVariantCount; i++) {
		int w = 0, h = 0;
		pixels[i] = stbi_load(kPaths[i], &w, &h, nullptr, 4);
		if (!pixels[i]) {
			logger::error("PineNeedles: failed to load needle sprite '{}'", kPaths[i]);
			for (int j = 0; j < i; j++)
				stbi_image_free(pixels[j]);
			return false;
		}
		if (i == 0) {
			tileWidth = w;
			tileHeight = h;
		} else if (w != tileWidth || h != tileHeight) {
			logger::error("PineNeedles: needle sprite '{}' is {}x{}, expected {}x{} (all 4 variants must match)", kPaths[i], w, h, tileWidth, tileHeight);
			for (int j = 0; j <= i; j++)
				stbi_image_free(pixels[j]);
			return false;
		}
	}

	// Composited into a single 2x2 atlas (one plain Texture2D, not a Texture2D ARRAY) rather than
	// binding the 4 variants as array slices -- Texture2DArray + D3D11_RESOURCE_MISC_GENERATE_MIPS
	// is a much less common D3D11 feature combination than a single Texture2D with auto-generated
	// mips, which this codebase already uses successfully elsewhere (see
	// Util::IconLoader.cpp's LoadTextureFromFile, the exact same pattern this mirrors).
	const int atlasWidth = tileWidth * kAtlasCols;
	const int atlasHeight = tileHeight * kAtlasRows;
	eastl::vector<unsigned char> atlasPixels(static_cast<size_t>(atlasWidth) * atlasHeight * 4, 0);
	for (int i = 0; i < kVariantCount; i++) {
		int col = i % kAtlasCols;
		int row = i / kAtlasCols;
		int destOriginX = col * tileWidth;
		int destOriginY = row * tileHeight;
		for (int y = 0; y < tileHeight; y++) {
			unsigned char* dst = atlasPixels.data() + ((size_t)(destOriginY + y) * atlasWidth + destOriginX) * 4;
			unsigned char* src = pixels[i] + (size_t)y * tileWidth * 4;
			memcpy(dst, src, (size_t)tileWidth * 4);
		}
		stbi_image_free(pixels[i]);
	}

	D3D11_TEXTURE2D_DESC desc{};
	desc.Width = atlasWidth;
	desc.Height = atlasHeight;
	desc.MipLevels = 0;  // full auto-generated chain, see GenerateMips below
	desc.ArraySize = 1;
	// _SRGB, not plain UNORM: the PNG stores gamma-encoded color (standard for any exported image),
	// but the scene this renders into is HDR-linear before tonemapping (PineNeedles::Draw() writes
	// straight into the main scene color target ahead of the tonemap/post-process pass, same as any
	// other lit geometry). Reading the raw gamma-encoded bytes as if they were already linear light
	// values makes them read as too bright/washed out once tonemapped -- exactly the pale grey/white
	// look the sprite showed in-game even with every lighting/backlight term in the pixel shader
	// turned off, which is what pointed at the texture's color-space declaration itself rather than
	// anything in the shader math. _SRGB makes the GPU decode gamma->linear on every sample
	// (including mip generation, which also then filters correctly in linear light instead of in
	// gamma space).
	desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	desc.SampleDesc.Count = 1;
	desc.SampleDesc.Quality = 0;
	desc.Usage = D3D11_USAGE_DEFAULT;
	desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
	desc.CPUAccessFlags = 0;
	desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;

	ID3D11Texture2D* texture = nullptr;
	HRESULT hr = device->CreateTexture2D(&desc, nullptr, &texture);
	if (FAILED(hr) || !texture) {
		logger::error("PineNeedles: failed to create needle sprite atlas texture");
		return false;
	}
	Util::SetResourceName(texture, "PineNeedles::NeedleTextureAtlas");

	// Only mip 0 has real data yet -- GenerateMips (below) fills in the rest, same as
	// Util::IconLoader.cpp's LoadTextureFromFile. This is the actual fix for the earlier real-
	// sprite attempt's blurry/aliased look, which used a single-mip texture.
	context->UpdateSubresource(texture, 0, nullptr, atlasPixels.data(), atlasWidth * 4, 0);

	D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
	srvDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
	srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
	srvDesc.Texture2D.MostDetailedMip = 0;
	srvDesc.Texture2D.MipLevels = static_cast<UINT>(-1);

	hr = device->CreateShaderResourceView(texture, &srvDesc, &needleTextureArraySrv);
	texture->Release();
	if (FAILED(hr)) {
		logger::error("PineNeedles: failed to create needle sprite SRV");
		return false;
	}
	Util::SetResourceName(needleTextureArraySrv, "PineNeedles::NeedleTextureAtlasSRV");

	context->GenerateMips(needleTextureArraySrv);

	D3D11_SAMPLER_DESC sampDesc{};
	sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	// Clamp, not wrap -- each sprite has transparent padding at its edges, and wrap addressing
	// would bleed the opposite edge's padding into the filtered result there.
	sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
	sampDesc.MaxLOD = D3D11_FLOAT32_MAX;
	hr = device->CreateSamplerState(&sampDesc, &needleSampler);
	if (FAILED(hr)) {
		logger::error("PineNeedles: failed to create needle sampler state");
		return false;
	}
	Util::SetResourceName(needleSampler, "PineNeedles::NeedleSampler");

	logger::info("[PINE NEEDLES] Loaded {} needle sprite variants into a {}x{} atlas", kVariantCount, atlasWidth, atlasHeight);
	return true;
}

void PineNeedles::SetupResources()
{
	perFrame = new ConstantBuffer(ConstantBufferDesc<PerFrame>());
	vsParams = new ConstantBuffer(ConstantBufferDesc<VSParams>());
	psParams = new ConstantBuffer(ConstantBufferDesc<PSParams>());

	{
		// Default-constructed Particle{} zero-inits every member (float3's SimpleMath default
		// ctor zeros; plain float/uint members zero under value-initialization) -- age == 0 ==
		// lifetime means age >= lifetime is already true, so every slot naturally respawns on its
		// own first sim step instead of needing a separate GPU init pass.
		eastl::vector<Particle> zeroed(kNumParticles);

		D3D11_SUBRESOURCE_DATA initData{};
		initData.pSysMem = zeroed.data();

		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DEFAULT;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(Particle);
		sbDesc.ByteWidth = sizeof(Particle) * kNumParticles;
		particleBuffer = eastl::make_unique<Buffer>(sbDesc, &initData, "PineNeedles::Particles");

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
	}

	{
		D3D11_BUFFER_DESC sbDesc{};
		sbDesc.Usage = D3D11_USAGE_DYNAMIC;
		sbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		sbDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		sbDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
		sbDesc.StructureByteStride = sizeof(EmitterPacked);
		sbDesc.ByteWidth = sizeof(EmitterPacked) * kMaxEmitters;
		emitterBuffer = eastl::make_unique<Buffer>(sbDesc, nullptr, "PineNeedles::Emitters");

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
		srvDesc.Format = DXGI_FORMAT_UNKNOWN;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
		srvDesc.Buffer.FirstElement = 0;
		srvDesc.Buffer.NumElements = kMaxEmitters;
		emitterBuffer->CreateSRV(srvDesc);
	}

	LoadNeedleTextures();
}

void PineNeedles::ClearShaderCache()
{
	if (pineNeedleUpdateCS)
		pineNeedleUpdateCS->Release();
	pineNeedleUpdateCS = nullptr;

	if (pineNeedleVertexShader)
		pineNeedleVertexShader->Release();
	pineNeedleVertexShader = nullptr;

	if (pineNeedlePixelShader)
		pineNeedlePixelShader->Release();
	pineNeedlePixelShader = nullptr;
}

ID3D11VertexShader* PineNeedles::GetPineNeedleVertexShader()
{
	if (!pineNeedleVertexShader) {
		logger::debug("Compiling PineNeedleVS");
		pineNeedleVertexShader = static_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\PineNeedles\\PineNeedleVS.hlsl", {}, "vs_5_0"));
	}
	return pineNeedleVertexShader;
}

ID3D11PixelShader* PineNeedles::GetPineNeedlePixelShader()
{
	if (!pineNeedlePixelShader) {
		logger::debug("Compiling PineNeedlePS");
		pineNeedlePixelShader = static_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\PineNeedles\\PineNeedlePS.hlsl", {}, "ps_5_0"));
	}
	return pineNeedlePixelShader;
}

ID3D11ComputeShader* PineNeedles::GetPineNeedleUpdateCS()
{
	if (!pineNeedleUpdateCS) {
		logger::debug("Compiling PineNeedleUpdateCS");
		pineNeedleUpdateCS = static_cast<ID3D11ComputeShader*>(Util::CompileShader(L"Data\\Shaders\\PineNeedles\\PineNeedleUpdateCS.hlsl", {}, "cs_5_0"));
	}
	return pineNeedleUpdateCS;
}

void PineNeedles::UpdateParticles()
{
	auto context = globals::d3d::context;

	// Fixed-size upload (kMaxEmitters slots) regardless of how many emitters are actually live --
	// PerFrame::EmitterCount below is what tells the shader how many entries to treat as valid,
	// not the buffer size, so unused trailing slots are harmless zeroed padding.
	eastl::vector<EmitterPacked> packedEmitters(kMaxEmitters);
	size_t liveCount = std::min(emitters.size(), (size_t)kMaxEmitters);
	for (size_t i = 0; i < liveCount; i++) {
		const auto& pos = emitters[i].position;
		packedEmitters[i].position = float3(pos.x, pos.y, pos.z);
		// Placeholder canopy radius for Phase 2 -- real per-tree bounds/canopy-band tuning is a
		// later polish pass (see plan).
		packedEmitters[i].radius = 300.0f;
	}

	{
		D3D11_MAPPED_SUBRESOURCE mapped;
		DX::ThrowIfFailed(context->Map(emitterBuffer->resource.get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped));
		memcpy(mapped.pData, packedEmitters.data(), sizeof(EmitterPacked) * kMaxEmitters);
		context->Unmap(emitterBuffer->resource.get(), 0);
	}

	PerFrame perFrameData{};
	perFrameData.Time = accumulatedTime;
	perFrameData.DeltaTime = *globals::game::deltaTime;
	if (auto calendar = RE::Calendar::GetSingleton())
		perFrameData.GameHoursPassed = calendar->GetHoursPassed();
	perFrameData.EmitterCount = (uint32_t)liveCount;
	perFrame->Update(perFrameData);

	ID3D11Buffer* buffers[1] = { perFrame->CB() };
	context->CSSetConstantBuffers(0, 1, buffers);

	ID3D11ShaderResourceView* srvs[] = { emitterBuffer->srv.get() };
	context->CSSetShaderResources(0, ARRAYSIZE(srvs), srvs);

	// Same wind gust texture RunGrass.hlsl's grass reads (bound at the same t101 slot
	// WindField.hlsli hardcodes) -- see PineNeedleUpdateCS.hlsl's WindField::SampleBend usage.
	// Left unbound if WindField isn't loaded/enabled; WindField::SampleBend on an unbound SRV
	// reads back 0 (D3D11's defined behavior for unbound resource reads), which is exactly "no
	// wind" -- a safe, harmless fallback rather than something that needs its own branch.
	auto& windField = globals::features::windField;
	if (windField.loaded && windField.windFieldTexture) {
		ID3D11ShaderResourceView* windSrvs[] = { windField.windFieldTexture->srv.get() };
		context->CSSetShaderResources(101, ARRAYSIZE(windSrvs), windSrvs);
	}

	ID3D11UnorderedAccessView* uavs[] = { particleBuffer->uav.get() };
	context->CSSetUnorderedAccessViews(0, ARRAYSIZE(uavs), uavs, nullptr);

	context->CSSetShader(GetPineNeedleUpdateCS(), nullptr, 0);
	globals::profiler->BeginPass("PineNeedles::ParticleUpdate");
	context->Dispatch((kNumParticles + 63) / 64, 1, 1);
	globals::profiler->EndPass();

	context->CSSetShader(nullptr, nullptr, 0);

	ID3D11ShaderResourceView* null_srvs[1] = { nullptr };
	context->CSSetShaderResources(0, 1, null_srvs);
	context->CSSetShaderResources(101, 1, null_srvs);

	ID3D11UnorderedAccessView* null_uavs[1] = { nullptr };
	context->CSSetUnorderedAccessViews(0, 1, null_uavs, nullptr);

	// TEMPORARY DEBUG: forces particle slots 0-3 into four huge, static, vertical needles standing
	// in a ring around the player (N/E/S/W), each facing back toward the player -- lets the user
	// directly inspect the sprite's actual in-game color/appearance at a size where there's no
	// ambiguity, without needing to know which way the camera happens to be facing (whichever
	// quadrant they're looking at, one of the four is close to face-on). The first version of this
	// placed a single flat, horizontal needle right at the player's own position -- from a normal
	// eye-level camera that's viewed almost exactly edge-on (reads as a thin line, easy to miss
	// entirely), which is exactly what happened. Runs every frame *after* the compute dispatch
	// above, so it unconditionally overwrites whatever the normal sim just computed for these
	// slots -- physics still technically runs on them, but gets clobbered back to this fixed state
	// immediately after, so they read as motionless. Remove once the color question is settled.
	if (debugGiantNeedle) {
		if (auto player = globals::game::player) {
			auto pos = player->GetPosition();
			static bool loggedThisSession = false;
			if (!loggedThisSession) {
				loggedThisSession = true;
				logger::info("[PINE NEEDLES] [DEBUG] Giant needle ring ENABLED. Player pos: ({:.1f}, {:.1f}, {:.1f}). "
							 "Writing 4 particles to buffer slots 0-3, sizeof(Particle)={}.",
					pos.x, pos.y, pos.z, sizeof(Particle));
			}
			static const float2 kDirs[4] = { { 0.0f, 1.0f }, { 1.0f, 0.0f }, { 0.0f, -1.0f }, { -1.0f, 0.0f } };
			static const float kRingRadius = 300.0f;
			static const float kHeightOffset = 60.0f;

			Particle debugParticles[4]{};
			for (int i = 0; i < 4; i++) {
				float2 dir = kDirs[i];
				Particle& p = debugParticles[i];
				p.position = float3(pos.x + dir.x * kRingRadius, pos.y + dir.y * kRingRadius, pos.z + kHeightOffset);
				// Vertical plane (basisU = world up) whose basisV is dir rotated 90 degrees, so the
				// quad's face normal (cross(basisU, basisV)) points back toward -dir, i.e. toward
				// the player standing at the ring's center.
				p.basisU = float3(0.0f, 0.0f, 1.0f);
				p.basisV = float3(-dir.y, dir.x, 0.0f);
				p.rotAxis = float3(0.0f, 0.0f, 1.0f);
				// Must NOT be 0 -- PineNeedleVS.hlsl fades particles in over the first 10% of their
				// life (age/lifetime) and out over the last 20%. Since this whole block re-pins
				// age back every single frame, age == 0 permanently parked it at "just spawned,
				// still fading in," so o.Alpha stayed exactly 0 forever -- the actual reason
				// nothing showed up before, not the flat/edge-on orientation the previous attempt
				// blamed. Sitting at the lifetime midpoint keeps both fadeIn and fadeOut saturated
				// to 1 every frame.
				p.age = 5e5f;
				p.lifetime = 1e6f;
				p.omega = 0.0f;
				p.emitterIndex = 0;
				// settings.NeedleHalfLength defaults to 4.0 -- scale 20 makes the full needle
				// ~2*4*20 = 160 units long, close to Skyrim's own ~128-unit character height.
				p.scale = 20.0f;
				p.groundState = 0.0f;
				p.textureVariant = 0.0f;
			}

			D3D11_BOX box{};
			box.left = 0;
			box.right = sizeof(Particle) * 4;
			box.top = 0;
			box.bottom = 1;
			box.front = 0;
			box.back = 1;
			// SrcRowPitch/SrcDepthPitch must be 0 for a buffer resource (they're meaningless for a
			// 1-D byte range) -- passing the data size there, as an earlier version of this did, is
			// against the documented contract and a real candidate for why the debug particles
			// never actually showed up despite everything else about them looking correct.
			context->UpdateSubresource(particleBuffer->resource.get(), 0, &box, debugParticles, 0, 0);
		}
	}
}

void PineNeedles::Draw()
{
	if (!settings.EnablePineNeedles)
		return;

	// Same check DrawVolumetricRays uses: no particles indoors, matching the "tree-bound, never a
	// global effect" requirement this whole feature is built around (interiors have no pine
	// trees, so emitters would already be empty here anyway -- this is cheap extra insurance).
	if (Util::IsInterior())
		return;

	// Deferred::DeferredPasses() (where this Draw() call lives) also runs during DynamicCubemaps'
	// reflection-cubemap face captures (Deferred.cpp's BSCubeMapCamera_RenderCubemap hook sets
	// this flag around calling the original cubemap render function, which reuses the same
	// opaque/blended-decals/deferred pipeline with a mirrored camera). Skip rendering needles
	// into that capture -- not the cause of the "doubled needle" bug this session chased for a
	// long time (that turned out to be a numerical instability in the particle physics, see
	// PineNeedleUpdateCS.hlsl's drag comment), but still the correct behavior regardless: needles
	// shouldn't get baked into reflection probes at all.
	if (globals::state->permutationData.ExtraShaderDescriptor & static_cast<uint32_t>(State::ExtraShaderDescriptors::IsReflections))
		return;

	auto vs = GetPineNeedleVertexShader();
	auto ps = GetPineNeedlePixelShader();
	if (!vs || !ps)
		return;

	auto device = globals::d3d::device;
	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;

	if (!alphaBlendState) {
		D3D11_BLEND_DESC blendDesc{};
		blendDesc.RenderTarget[0].BlendEnable = TRUE;
		blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
		blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
		blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
		blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
		blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
		DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, &alphaBlendState));
		Util::SetResourceName(alphaBlendState, "PineNeedles::AlphaBlendState");
	}

	if (!depthTestNoWriteState) {
		// Test against the real scene depth (so needles are occluded by terrain/trees/buildings)
		// but never write it -- these are translucent sprites, not opaque geometry, and shouldn't
		// occlude each other or anything drawn afterward (water, other transparency).
		D3D11_DEPTH_STENCIL_DESC desc{};
		desc.DepthEnable = TRUE;
		desc.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		desc.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		desc.StencilEnable = FALSE;
		DX::ThrowIfFailed(device->CreateDepthStencilState(&desc, &depthTestNoWriteState));
		Util::SetResourceName(depthTestNoWriteState, "PineNeedles::DepthTestNoWriteState");
	}

	if (!cullNoneRasterizerState) {
		D3D11_RASTERIZER_DESC desc{};
		desc.FillMode = D3D11_FILL_SOLID;
		desc.CullMode = D3D11_CULL_NONE;
		desc.DepthClipEnable = TRUE;
		DX::ThrowIfFailed(device->CreateRasterizerState(&desc, &cullNoneRasterizerState));
		Util::SetResourceName(cullNoneRasterizerState, "PineNeedles::CullNoneRasterizerState");
	}

	// Save only the state this draw call actually touches -- everything vanilla rendering needs
	// afterward (water, transparency) is restored exactly as it was.
	winrt::com_ptr<ID3D11InputLayout> prevInputLayout;
	D3D11_PRIMITIVE_TOPOLOGY prevTopology;
	winrt::com_ptr<ID3D11VertexShader> prevVS;
	winrt::com_ptr<ID3D11ShaderResourceView> prevVSSrv0;
	winrt::com_ptr<ID3D11Buffer> prevVSCb0;
	winrt::com_ptr<ID3D11PixelShader> prevPS;
	winrt::com_ptr<ID3D11ShaderResourceView> prevPSSrv0;
	winrt::com_ptr<ID3D11SamplerState> prevPSSamp0;
	winrt::com_ptr<ID3D11Buffer> prevPSCb0;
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
	context->PSGetShaderResources(0, 1, prevPSSrv0.put());
	context->PSGetSamplers(0, 1, prevPSSamp0.put());
	context->PSGetConstantBuffers(0, 1, prevPSCb0.put());
	context->RSGetState(prevRS.put());
	context->RSGetViewports(&prevNumViewports, &prevViewport);
	ID3D11RenderTargetView* prevRTVsRaw[1] = { nullptr };
	context->OMGetRenderTargets(1, prevRTVsRaw, prevDSV.put());
	prevRTVs[0].attach(prevRTVsRaw[0]);
	context->OMGetBlendState(prevBlendState.put(), prevBlendFactor, &prevSampleMask);
	context->OMGetDepthStencilState(prevDepthStencilState.put(), &prevStencilRef);

	auto& mainRT = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	auto& mainDepth = renderer->GetDepthStencilData().depthStencils[RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN];

	// The earlier "nothing visible" bug turned out to be the camera-relative-position bug (see
	// PineNeedleVS.hlsl), not the DSV pairing this was bisecting -- real depth-tested occlusion
	// restored now that positioning is confirmed correct.
	ID3D11RenderTargetView* rtvs[1] = { mainRT.RTV };
	context->OMSetRenderTargets(1, rtvs, mainDepth.views[0]);

	float blendFactor[4] = { 0, 0, 0, 0 };
	context->OMSetBlendState(alphaBlendState, blendFactor, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthTestNoWriteState, 0);
	context->RSSetState(cullNoneRasterizerState);

	// DIAGNOSTIC (temporary): this explicit viewport re-set was added early on as a safety measure
	// (matching Effects11::DrawVolumetricRays), before the real "nothing visible" cause turned out
	// to be the camera-relative-position bug, not the viewport. Never actually confirmed necessary
	// -- removed now to test whether it (e.g. a dynamic-resolution size mismatch against the
	// depth buffer's real internal resolution) is contributing to the "always doubled" look,
	// leaving whatever viewport is already bound at this point in the frame untouched instead.

	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

	VSParams vsParamsData{};
	vsParamsData.HalfLength = settings.NeedleHalfLength;
	vsParamsData.HalfWidth = settings.NeedleHalfWidth;
	vsParamsData.Transparency = settings.NeedleTransparency;
	vsParams->Update(vsParamsData);

	context->VSSetShader(vs, nullptr, 0);
	ID3D11ShaderResourceView* srvs[] = { particleBuffer->srv.get() };
	context->VSSetShaderResources(0, ARRAYSIZE(srvs), srvs);
	ID3D11Buffer* vsCbs[] = { vsParams->CB() };
	context->VSSetConstantBuffers(0, ARRAYSIZE(vsCbs), vsCbs);

	PSParams psParamsData{};
	psParamsData.AlphaLow = settings.NeedleAlphaLow;
	psParamsData.AlphaHigh = settings.NeedleAlphaHigh;
	psParamsData.LightFloor = settings.NeedleLightFloor;
	psParamsData.BacklightIntensity = settings.NeedleBacklightIntensity;
	psParams->Update(psParamsData);

	context->PSSetShader(ps, nullptr, 0);
	ID3D11ShaderResourceView* psSrvs[] = { needleTextureArraySrv };
	context->PSSetShaderResources(0, ARRAYSIZE(psSrvs), psSrvs);
	ID3D11SamplerState* psSamps[] = { needleSampler };
	context->PSSetSamplers(0, ARRAYSIZE(psSamps), psSamps);
	ID3D11Buffer* psCbs[] = { psParams->CB() };
	context->PSSetConstantBuffers(0, ARRAYSIZE(psCbs), psCbs);

	globals::profiler->BeginPass("PineNeedles::Draw");
	context->DrawInstanced(6, kNumParticles, 0, 0);
	globals::profiler->EndPass();

	// Unbind our SRV so next frame's compute dispatch (which binds the same buffer as a UAV) never
	// sees it also bound as a shader input.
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
	ID3D11ShaderResourceView* restorePSSrv0[1] = { prevPSSrv0.get() };
	context->PSSetShaderResources(0, 1, restorePSSrv0);
	ID3D11SamplerState* restorePSSamp0[1] = { prevPSSamp0.get() };
	context->PSSetSamplers(0, 1, restorePSSamp0);
	ID3D11Buffer* restorePSCb0[1] = { prevPSCb0.get() };
	context->PSSetConstantBuffers(0, 1, restorePSCb0);
	context->RSSetState(prevRS.get());
	if (prevNumViewports > 0)
		context->RSSetViewports(prevNumViewports, &prevViewport);
	ID3D11RenderTargetView* restoreRTVs[1] = { prevRTVs[0].get() };
	context->OMSetRenderTargets(1, restoreRTVs, prevDSV.get());
	context->OMSetBlendState(prevBlendState.get(), prevBlendFactor, prevSampleMask);
	context->OMSetDepthStencilState(prevDepthStencilState.get(), prevStencilRef);
}


void PineNeedles::Prepass()
{
	if (!settings.EnablePineNeedles)
		return;

	static std::chrono::steady_clock::time_point lastScan{};
	auto now = std::chrono::steady_clock::now();
	bool firstRun = lastScan.time_since_epoch().count() == 0;
	if (firstRun || std::chrono::duration<float>(now - lastScan).count() >= kRescanIntervalSeconds) {
		lastScan = now;
		RescanEmitters();
	}

	accumulatedTime += *globals::game::deltaTime;
	UpdateParticles();
}

#undef I18N_KEY_PREFIX

#include "framework.h"
#include "mdkgltf.h"
#include "mdkscene.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <vector>
#include <string>
#include <cfloat>
#include <algorithm>
#include <tuple>
#include <cmath>

#include "resource.h"

extern HINSTANCE g_hInst;	// mdkvulkan.dll (シェーダーはこの DLL のリソース)

// シェーダーの SceneUniforms ブロック (std140) と同じ並び。フレームごとに 1 回書き換える。
// P と V は目ごと (シェーダーが gl_ViewIndex で選ぶ)
struct SceneUniforms
{
	glm::mat4 P[CMDKScene::MAX_VIEWS];
	glm::mat4 V[CMDKScene::MAX_VIEWS];
	glm::vec4 CameraPosition[CMDKScene::MAX_VIEWS];	// 視点の位置 (ワールド座標)
	glm::vec4 AmbientColor;
	uint32_t nLightCount;
	uint32_t pad[3];
};

// シェーダーの Light (std430) と同じ並び
struct GPULight
{
	glm::vec4 ColorIntensity;
	glm::vec4 PositionRange;	// w : 届く距離 (0 なら制限なし)
	glm::vec4 DirectionType;	// w : MDKLightType
	glm::vec4 Spot;				// x, y : 円錐の減衰の係数 (cos の角度に掛けて足す)
};

// シェーダーの ObjectData (std430) と同じ並び。物体 (描画単位) ごとに 1 つ
struct GPUObject
{
	glm::mat4 M;
	glm::vec4 BaseColor;
	glm::vec4 Sphere;			// ワールド座標での境界球
	glm::uvec4 Draw;			// 間接描画コマンドの番号, そのコマンドのインスタンスの開始位置, モデルの種類, indexCount
	glm::vec4 LodSphere;		// MSFT_lod : LOD グループ全体の境界球
	glm::vec4 Lod;				// MSFT_lod : 画面占有率の下限, 上限 (負なら上限なし), LOD レベル。w : 半透明なら 1
};
// アニメーションでは GPUObject の先頭 (M, BaseColor, Sphere) だけを書き換える
static_assert(offsetof(GPUObject, Sphere) + sizeof(glm::vec4) == sizeof(MDKObjectTransform), "MDKObjectTransform must match the head of GPUObject");

// cull.comp の CullUniforms ブロック (std140) と同じ並び。両目で共通の値で、フレームごとに 1 回書き換える
struct CullUniforms
{
	// 視錐台カリング : 両目の視錐台を包む 1 つの視錐台。
	// FrustumView はワールド → その視錐台の視点 (両目の後ろ) の座標への変換。
	// FrustumTan は中心からの各辺の傾き (x/距離, y/距離) で、左, 右, 下, 上 の順 (外向きが正)。
	// FrustumDepth は x = near, y = far (視点から前方への距離), z = 1 なら判定しない (すべて視錐台の中とする)
	glm::mat4 FrustumView;
	glm::vec4 FrustumTan;
	glm::vec4 FrustumDepth;
	// LOD : xyz = 両目の中点 (ワールド座標), w = 両目の P00 * P11 の平均 (画面占有率の倍率)
	glm::vec4 LodEye;
	// オクルージョンカリング : 目ごとのビュー行列と射影 (x = P00, y = P11, z = P20, w = P21。y と w は Y 反転前の値)、
	// OcclusionDepth は x = near, y = far, z = ビューの数
	glm::mat4 OcclusionView[CMDKScene::MAX_VIEWS];
	glm::vec4 OcclusionProj[CMDKScene::MAX_VIEWS];
	glm::vec4 OcclusionDepth;
};

// cull.comp の push constant と同じ並び
struct CullParams
{
	float pyramidWidth;
	float pyramidHeight;
	uint32_t objectCount;
	uint32_t pass;
	uint32_t modelMask;
	uint32_t occlusionEnabled;
	uint32_t frustumEnabled;
	uint32_t lodEnabled;
};

// cull.comp の Stats と同じ並び
struct GPUCullStats
{
	uint32_t nDrawnEarly;
	uint32_t nDrawnLate;
	uint32_t nOccluded;
	uint32_t nTriangles;
	uint32_t nFrustumCulled;
	uint32_t nDrawCalls;
	uint32_t nLodSkipped;
};

// デフォルトのライト。mdkobo の初期の視点から見て、手前の上から当たる。
// 軸に平行な面の明るさがそろって稜線が見えなくならないように、X, Y, Z の成分を変えてある
static const MDKLight DEFAULT_LIGHT = { MDK_LIGHT_DIRECTIONAL, { 1, 1, 1 }, 1.0f, { 0, 0, 0 }, { -3, -6, 4 }, 0.0f, 0.0f, 0.0f };
// 環境光。ライトの当たらない面も形が分かる明るさにする
static const glm::vec4 AMBIENT_COLOR(0.2f, 0.2f, 0.2f, 0.0f);
static const uint32_t CULL_GROUP_SIZE = 64;			// cull.comp の local_size_x
static const uint32_t REDUCE_GROUP_SIZE = 16;		// depthreduce.comp の local_size_x, y
static const uint32_t SKIN_GROUP_SIZE = 64;			// skin.comp の local_size_x
static const uint32_t SKIN_SOURCE_WORDS = 12;		// skin.comp の元の頂点 1 つのワード数
static const uint32_t VERTEX_FLOATS = 8;			// 頂点バッファの 1 頂点の float の数 (位置(3), 法線(3), UV(2))

// skin.comp の push constant と同じ並び
struct SkinParams
{
	uint32_t srcFirst;
	uint32_t dstFirst;
	uint32_t vertexCount;
	uint32_t jointFirst;
};

// 射影行列 (GetHMDMatrixProjectionEye と同じ frustumRH_ZO の Y 反転) から、視錐台の辺の傾きと near, far を求める。
// 視点座標 (前方が -z) で、距離 d (= -z) の位置での x/d, y/d の範囲 [xMin, xMax], [yMin, yMax]
static void GetProjectionExtent(const glm::mat4& P, float* pxMin, float* pxMax, float* pyMin, float* pyMax, float* pNear, float* pFar)
{
	// NDC の x = P00 * (x/d) - P20 なので、x_ndc = ±1 のとき x/d = (±1 + P20) / P00。y も同じ (Y 反転で P11, P21 が
	// どちらも符号が変わるので、2 つの値が入れ替わるだけ)
	float x0 = (-1.0f + P[2][0]) / P[0][0];
	float x1 = (1.0f + P[2][0]) / P[0][0];
	float y0 = (-1.0f + P[2][1]) / P[1][1];
	float y1 = (1.0f + P[2][1]) / P[1][1];
	*pxMin = std::min(x0, x1);
	*pxMax = std::max(x0, x1);
	*pyMin = std::min(y0, y1);
	*pyMax = std::max(y0, y1);
	// [2][2] = f / (n - f), [3][2] = -f n / (f - n)
	float A = P[2][2];
	float B = P[3][2];
	*pNear = B / A;
	*pFar = B / (A + 1.0f);
}

// 両目の視錐台を包む 1 つの視錐台を作る (視錐台カリング用)。
// 向きは左目と同じにし、視点は両目の中点の真後ろの、両目がちょうど中に入る位置に置く。
// 辺の傾きは、両目の視錐台の 4 隅の方向のうち最も外側のもの。視点 (頂点) が両目を含み、辺の傾きが
// どの目の視線の方向も含むので、両目の視錐台 (錐体なので、目の位置 + 隅の方向の凸包) はこの中に入る。
// 両目の向きが大きく違う (隅の方向が後ろを向く) などで作れないときは false を返す
// ビューが 1 つ (2 つの目が同じ行列) のときは、そのビューの視錐台そのものになる
static bool ComputeCullFrustum(const glm::mat4 Views[CMDKScene::MAX_VIEWS], const glm::mat4 Projections[CMDKScene::MAX_VIEWS],
	glm::mat4* pFrustumView, glm::vec4* pFrustumTan, glm::vec4* pFrustumDepth)
{
	const uint32_t N = CMDKScene::MAX_VIEWS;
	glm::mat4 eyeToWorld[N];
	glm::vec3 mid(0.0f);
	for (uint32_t i = 0; i < N; i++)
	{
		eyeToWorld[i] = glm::inverse(Views[i]);
		mid += glm::vec3(eyeToWorld[i][3]) / (float)N;
	}
	// 包む視錐台の座標軸 (ワールド → 包む視錐台の座標は R の転置)
	glm::mat3 R = glm::mat3(eyeToWorld[0]);
	glm::mat3 Rt = glm::transpose(R);

	const float MIN_TAN = 1.0e-3f;
	float tan[4] = { -FLT_MAX, -FLT_MAX, -FLT_MAX, -FLT_MAX };	// 左, 右, 下, 上
	glm::vec3 eyes[N];
	glm::vec3 nearCorners[N][4];
	glm::vec3 farCorners[N][4];
	for (uint32_t i = 0; i < N; i++)
	{
		float xMin, xMax, yMin, yMax, zNear, zFar;
		GetProjectionExtent(Projections[i], &xMin, &xMax, &yMin, &yMax, &zNear, &zFar);
		glm::mat3 eyeR = Rt * glm::mat3(eyeToWorld[i]);		// 目の座標 → 包む視錐台の座標 (回転)
		eyes[i] = Rt * (glm::vec3(eyeToWorld[i][3]) - mid);
		const glm::vec2 corners[4] = { { xMin, yMin }, { xMax, yMin }, { xMin, yMax }, { xMax, yMax } };
		for (int c = 0; c < 4; c++)
		{
			glm::vec3 dir = eyeR * glm::vec3(corners[c], -1.0f);
			if (dir.z > -1.0e-4f)
			{
				return false;
			}
			float sx = dir.x / -dir.z;
			float sy = dir.y / -dir.z;
			tan[0] = std::max(tan[0], -sx);
			tan[1] = std::max(tan[1], sx);
			tan[2] = std::max(tan[2], -sy);
			tan[3] = std::max(tan[3], sy);
			nearCorners[i][c] = eyes[i] + dir * zNear;
			farCorners[i][c] = eyes[i] + dir * zFar;
		}
	}
	for (int k = 0; k < 4; k++)
	{
		if (tan[k] < MIN_TAN)
		{
			return false;
		}
	}

	// 視点 (0, 0, az) : どの目も 4 つの辺の内側に入る最も前の位置
	float az = -FLT_MAX;
	for (uint32_t i = 0; i < N; i++)
	{
		const glm::vec3& p = eyes[i];
		float back = std::max({ 0.0f, -p.x / tan[0], p.x / tan[1], -p.y / tan[2], p.y / tan[3] });
		az = std::max(az, p.z + back);
	}

	// near, far : 視点から前方 (-z) への距離。両目の near 面の隅の最も手前と far 面の隅の最も奥
	float zNear = FLT_MAX;
	float zFar = 0.0f;
	for (uint32_t i = 0; i < N; i++)
	{
		for (int c = 0; c < 4; c++)
		{
			zNear = std::min(zNear, az - nearCorners[i][c].z);
			zFar = std::max(zFar, az - farCorners[i][c].z);
		}
	}

	glm::vec3 apex = mid + R * glm::vec3(0.0f, 0.0f, az);
	*pFrustumView = glm::mat4(Rt) * glm::translate(glm::mat4(1.0f), -apex);
	*pFrustumTan = glm::vec4(tan[0], tan[1], tan[2], tan[3]);
	*pFrustumDepth = glm::vec4(std::max(zNear, 0.0f), zFar, 0.0f, 0.0f);
	return true;
}

// ビューが 1 つのときは、Views と Projections の 2 番目に 1 番目と同じ行列が入っている
// (視錐台と LOD の視点は 1 つのビューのものと同じになる)
static void ComputeCullUniforms(const glm::mat4 Views[CMDKScene::MAX_VIEWS], const glm::mat4 Projections[CMDKScene::MAX_VIEWS],
	uint32_t nViewCount, CullUniforms* pUniforms)
{
	if (!ComputeCullFrustum(Views, Projections, &pUniforms->FrustumView, &pUniforms->FrustumTan, &pUniforms->FrustumDepth))
	{
		pUniforms->FrustumView = Views[0];
		pUniforms->FrustumTan = glm::vec4(1.0f);
		pUniforms->FrustumDepth = glm::vec4(0.0f, 1.0f, 1.0f, 0.0f);	// z = 1 : 判定しない
	}

	glm::vec3 mid(0.0f);
	float scale = 0.0f;
	for (uint32_t i = 0; i < CMDKScene::MAX_VIEWS; i++)
	{
		mid += glm::vec3(glm::inverse(Views[i])[3]) / (float)CMDKScene::MAX_VIEWS;
		scale += fabsf(Projections[i][0][0] * Projections[i][1][1]) / (float)CMDKScene::MAX_VIEWS;
	}
	pUniforms->LodEye = glm::vec4(mid, scale);

	for (uint32_t i = 0; i < CMDKScene::MAX_VIEWS; i++)
	{
		const glm::mat4& P = Projections[i];
		pUniforms->OcclusionView[i] = Views[i];
		// GetHMDMatrixProjectionEye は Y の行全体を反転しているので、P11 と P21 の符号を戻す
		pUniforms->OcclusionProj[i] = glm::vec4(P[0][0], -P[1][1], P[2][0], -P[2][1]);
	}
	float xMin, xMax, yMin, yMax, zNear, zFar;
	GetProjectionExtent(Projections[0], &xMin, &xMax, &yMin, &yMax, &zNear, &zFar);
	pUniforms->OcclusionDepth = glm::vec4(zNear, zFar, (float)nViewCount, 0.0f);
}

CMDKScene::CMDKScene()
	: m_context()
	, m_descriptorSetLayout(VK_NULL_HANDLE)
	, m_descriptorPool(VK_NULL_HANDLE)
	, m_pipelineLayout(VK_NULL_HANDLE)
	, m_pipeline(VK_NULL_HANDLE)
	, m_transparentPipelines()
	, m_uniformBuffer(VK_NULL_HANDLE)
	, m_uniformMemory(VK_NULL_HANDLE)
	, m_cullUniformBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_sampler(VK_NULL_HANDLE)
	, m_World(1.0f)
	, m_vertexBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_indexBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_objectBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_lightBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_drawTemplateBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_instanceBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_visibilityBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_statsBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_pStats(NULL)
	, m_nObjectCount(0)
	, m_hiddenBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_pHiddenBuffer(NULL)
	, m_bHiddenChanged(false)
	, m_nAnimationCount(0)
	, m_animationStaging({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_pAnimationStaging(NULL)
	, m_bAnimationChanged(false)
	, m_nSkinDestVertex(0)
	, m_nSkinDestCount(0)
	, m_skinSourceBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_jointBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_pJointBuffer(NULL)
	, m_bSkinChanged(false)
	, m_skinSetLayout(VK_NULL_HANDLE)
	, m_skinPipelineLayout(VK_NULL_HANDLE)
	, m_skinPipeline(VK_NULL_HANDLE)
	, m_skinPool(VK_NULL_HANDLE)
	, m_skinSet(VK_NULL_HANDLE)
	, m_nDrawCount(0)
	, m_nHostBufferBytes(0)
	// オクルージョンカリングは VK_EXT_sampler_filter_minmax があるときだけ ON にする (Init で決める)
	, m_bOcclusion(false)
	, m_bFrustum(true)
	, m_bLod(true)
	, m_cullSetLayout(VK_NULL_HANDLE)
	, m_cullPipelineLayout(VK_NULL_HANDLE)
	, m_cullPipeline(VK_NULL_HANDLE)
	, m_reduceSetLayout(VK_NULL_HANDLE)
	, m_reducePipelineLayout(VK_NULL_HANDLE)
	, m_reducePipeline(VK_NULL_HANDLE)
	, m_reduceSampler(VK_NULL_HANDLE)
	, m_pyramidPool(VK_NULL_HANDLE)
	, m_depthImage(VK_NULL_HANDLE)
	, m_pyramidImage(VK_NULL_HANDLE)
	, m_pyramidMemory(VK_NULL_HANDLE)
	, m_pyramidView(VK_NULL_HANDLE)
	, m_nPyramidWidth(0)
	, m_nPyramidHeight(0)
	, m_nPyramidLevels(0)
{
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		m_indirectBuffers[i] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
		m_cullSets[i] = VK_NULL_HANDLE;
	}
	for (uint32_t i = 0; i < MAX_VIEWS; i++)
	{
		m_Views[i] = glm::mat4(1.0f);
		m_Projections[i] = glm::mat4(1.0f);
		m_depthViews[i] = VK_NULL_HANDLE;
	}
}

CMDKScene::~CMDKScene()
{
}

bool CMDKScene::Init(const MDKVulkanContext& context)
{
	m_context = context;
	if (m_context.nViewCount < 1 || m_context.nViewCount > MAX_VIEWS)
	{
		return false;
	}
	m_bOcclusion = IsOcclusionCullingSupported();
	if (m_lights.empty())
	{
		m_lights.push_back(DEFAULT_LIGHT);
	}

	// 初期値を書き込んでおく (視点が分かったら SetViewProjection で書き換える)
	SceneUniforms uniforms = {};
	for (uint32_t i = 0; i < MAX_VIEWS; i++)
	{
		uniforms.P[i] = m_Projections[i];
		uniforms.V[i] = m_Views[i];
		uniforms.CameraPosition[i] = glm::inverse(m_Views[i])[3];
	}
	uniforms.AmbientColor = AMBIENT_COLOR;
	uniforms.nLightCount = (uint32_t)m_lights.size();
	if (!CreateBuffer(sizeof(uniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uniforms, &m_uniformBuffer, &m_uniformMemory))
	{
		return false;
	}
	CullUniforms cullUniforms;
	ComputeCullUniforms(m_Views, m_Projections, m_context.nViewCount, &cullUniforms);
	if (!CreateBuffer(sizeof(cullUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &cullUniforms, &m_cullUniformBuffer.buffer, &m_cullUniformBuffer.memory))
	{
		return false;
	}

	if (!CreateDescriptorSetLayout())
	{
		return false;
	}

	// 全テクスチャで共通のサンプラー (glTF の sampler は使わない)。ミップマップがあれば使う
	VkSamplerCreateInfo samplerInfo = {};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.maxLod = VK_LOD_CLAMP_NONE;
	if (vkCreateSampler(m_context.device, &samplerInfo, NULL, &m_sampler) != VK_SUCCESS)
	{
		return false;
	}

	// 0 番のテクスチャ : テクスチャのないマテリアルは白を使い、BaseColor だけで色を決める
	static const unsigned char white[4] = { 255, 255, 255, 255 };
	uint32_t nWhite = 0;
	if (!CreateTexture(VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, white, sizeof(white), &nWhite))
	{
		return false;
	}

	if (!CreatePipeline(IDR_SCENE_VSHADER, IDR_SCENE_FSHADER))
	{
		return false;
	}

	if (!CreateComputePipelines())
	{
		return false;
	}

	// リソースの立方体 (mdkgltf.dll のリソースの Cube.gltf) と、指定された glTF ファイルを順に読む。
	// CMDKglTF は読んだモデルをすべて持っておき、アニメーションの再生のときにモデルを選んで使う。
	// 読めないモデルがあっても、ほかのモデルだけで続ける
	CMDKglTF::GetInstance()->Clear();
	const size_t nFileCount = (std::min)(m_glTFFiles.size(), (size_t)MDK_MAX_MODELS - MDK_MODEL_GLTF);
	m_models.clear();
	m_models.resize(MDK_MODEL_GLTF + nFileCount);
	for (MDKModel& model : m_models)
	{
		model.bLoaded = false;
		model.bVisible = true;
		model.nglTFModel = -1;
		model.nAnimationCount = 0;
	}
	LoadModel(MDK_MODEL_RESOURCE, _T("Cube.gltf"), true);
	for (size_t i = 0; i < nFileCount; i++)
	{
		LoadModel(MDK_MODEL_GLTF + (int)i, m_glTFFiles[i].c_str(), false);
	}

	// 全モデルの頂点・インデックス・物体データを GPU に置く
	return BuildGPUScene();
}

// GPU がユニフォームバッファを使っていないとき (フェンスを待った後) に呼ぶこと
void CMDKScene::SetViewProjection(const glm::mat4 Views[MAX_VIEWS], const glm::mat4 Projections[MAX_VIEWS])
{
	SceneUniforms uniforms = {};
	for (uint32_t i = 0; i < MAX_VIEWS; i++)
	{
		m_Views[i] = Views[i];
		m_Projections[i] = Projections[i];
		uniforms.P[i] = Projections[i];
		uniforms.V[i] = Views[i];
		uniforms.CameraPosition[i] = glm::inverse(Views[i])[3];
	}
	uniforms.AmbientColor = AMBIENT_COLOR;
	uniforms.nLightCount = (uint32_t)m_lights.size();

	if (m_uniformMemory == VK_NULL_HANDLE)
	{
		return;
	}

	void* pMapped = NULL;
	if (vkMapMemory(m_context.device, m_uniformMemory, 0, sizeof(uniforms), 0, &pMapped) == VK_SUCCESS)
	{
		memcpy(pMapped, &uniforms, sizeof(uniforms));
		vkUnmapMemory(m_context.device, m_uniformMemory);
	}

	// カリング用 : 両目を包む視錐台、LOD の視点 (両目の中点)
	if (m_cullUniformBuffer.memory != VK_NULL_HANDLE)
	{
		CullUniforms cullUniforms;
		ComputeCullUniforms(m_Views, m_Projections, m_context.nViewCount, &cullUniforms);
		if (vkMapMemory(m_context.device, m_cullUniformBuffer.memory, 0, sizeof(cullUniforms), 0, &pMapped) == VK_SUCCESS)
		{
			memcpy(pMapped, &cullUniforms, sizeof(cullUniforms));
			vkUnmapMemory(m_context.device, m_cullUniformBuffer.memory);
		}
	}
}

bool CMDKScene::IsModelLoaded(int nModel) const
{
	return nModel >= 0 && nModel < (int)m_models.size() && m_models[nModel].bLoaded;
}

bool CMDKScene::IsModelVisible(int nModel) const
{
	return IsModelLoaded(nModel) && m_models[nModel].bVisible;
}

// 表示中のモデル全体の範囲 (ワールド座標の AABB)。表示中のモデルがなければ false
bool CMDKScene::GetVisibleBounds(glm::vec3* pMin, glm::vec3* pMax) const
{
	glm::vec3 vMin(FLT_MAX);
	glm::vec3 vMax(-FLT_MAX);
	for (int i = 0; i < (int)m_models.size(); i++)
	{
		if (IsModelVisible(i))
		{
			vMin = glm::min(vMin, m_models[i].vMin);
			vMax = glm::max(vMax, m_models[i].vMax);
		}
	}
	if (vMin.x > vMax.x)
	{
		return false;
	}
	*pMin = vMin;
	*pMax = vMax;
	return true;
}

// カリングの compute シェーダーに表示中のモデルを渡すだけなので、フレームの間ならいつ呼んでもよい
void CMDKScene::SetModelVisible(int nModel, bool bVisible)
{
	if (nModel < 0 || nModel >= (int)m_models.size())
	{
		return;
	}
	m_models[nModel].bVisible = bVisible;
}

int CMDKScene::FindModel(int nglTFModel) const
{
	for (int i = 0; i < (int)m_models.size(); i++)
	{
		if (m_models[i].bLoaded && m_models[i].nglTFModel == nglTFModel && nglTFModel >= 0)
		{
			return i;
		}
	}
	return -1;
}

bool CMDKScene::IsNodeVisible(int nglTFModel, int nNode) const
{
	int nModel = FindModel(nglTFModel);
	return nModel >= 0 && nNode >= 0 && nNode < (int)m_models[nModel].nodeVisible.size() && m_models[nModel].nodeVisible[nNode];
}

// 非表示の物体のビットは次の BeginFrame で作り直すので、フレームの間ならいつ呼んでもよい
void CMDKScene::SetNodeVisible(int nglTFModel, int nNode, bool bVisible)
{
	int nModel = FindModel(nglTFModel);
	if (nModel < 0 || nNode < 0 || nNode >= (int)m_models[nModel].nodeVisible.size() || m_models[nModel].nodeVisible[nNode] == bVisible)
	{
		return;
	}
	m_models[nModel].nodeVisible[nNode] = bVisible;
	m_bHiddenChanged = true;
}

// ノードの表示の状態から、非表示の物体のビットを作り直す。
// 表示するノードは、ノード自身とたどってきた親がすべて表示のもの (KHR_node_visibility と同じく、非表示のノードの子孫は描かない)
void CMDKScene::UpdateHiddenBits()
{
	std::vector<std::vector<bool>> shown(m_models.size());
	for (size_t m = 0; m < m_models.size(); m++)
	{
		const MDKModel& model = m_models[m];
		shown[m].assign(model.nodeVisible.size(), false);
		for (int nNode : model.nodeOrder)
		{
			int nParent = model.nodeParent[nNode];
			shown[m][nNode] = model.nodeVisible[nNode] && (nParent < 0 || shown[m][nParent]);
		}
	}
	std::fill(m_hiddenBits.begin(), m_hiddenBits.end(), 0u);
	for (size_t i = 0; i < m_objectNodes.size(); i++)
	{
		const std::vector<bool>& modelShown = shown[m_objectNodes[i].first];
		int nNode = m_objectNodes[i].second;
		if (nNode >= 0 && nNode < (int)modelShown.size() && !modelShown[nNode])
		{
			m_hiddenBits[i / 32] |= 1u << (i % 32);
		}
	}
}

bool CMDKScene::IsOcclusionCullingSupported() const
{
	return m_context.bSamplerMinMax;
}

bool CMDKScene::IsOcclusionCullingEnabled() const
{
	return m_bOcclusion;
}

void CMDKScene::SetOcclusionCulling(bool bEnable)
{
	m_bOcclusion = bEnable && IsOcclusionCullingSupported();
}

bool CMDKScene::IsFrustumCullingEnabled() const
{
	return m_bFrustum;
}

void CMDKScene::SetFrustumCulling(bool bEnable)
{
	m_bFrustum = bEnable;
}

bool CMDKScene::IsLodEnabled() const
{
	return m_bLod;
}

void CMDKScene::SetLodEnabled(bool bEnable)
{
	m_bLod = bEnable;
}

void CMDKScene::GetCullStats(MDKCullStats* pStats) const
{
	memset(pStats, 0, sizeof(*pStats));
	pStats->nObjects = m_nObjectCount;
	pStats->nDrawCommands = m_nDrawCount;
	pStats->nHostBufferBytes = m_nHostBufferBytes;
	if (m_pStats != NULL)
	{
		const GPUCullStats* pGPU = (const GPUCullStats*)m_pStats;
		pStats->nDrawnEarly = pGPU->nDrawnEarly;
		pStats->nDrawnLate = pGPU->nDrawnLate;
		pStats->nOccluded = pGPU->nOccluded;
		pStats->nFrustumCulled = pGPU->nFrustumCulled;
		pStats->nDrawCalls = pGPU->nDrawCalls;
		pStats->nLodSkipped = pGPU->nLodSkipped;
		pStats->nTriangles = pGPU->nTriangles;
	}
}

// 物体の範囲 (モデル座標の AABB) を Model で変換し、ワールド座標の境界球にする。
// pWorldMin と pWorldMax には、ワールド座標の AABB を返す
glm::vec4 CMDKScene::ComputeSphere(const glm::vec3& vMin, const glm::vec3& vMax, const glm::mat4& Model, glm::vec3* pWorldMin, glm::vec3* pWorldMax)
{
	glm::vec3 wMin(FLT_MAX);
	glm::vec3 wMax(-FLT_MAX);
	for (int i = 0; i < 8; i++)
	{
		glm::vec3 corner((i & 1) ? vMax.x : vMin.x, (i & 2) ? vMax.y : vMin.y, (i & 4) ? vMax.z : vMin.z);
		glm::vec3 p = glm::vec3(Model * glm::vec4(corner, 1.0f));
		wMin = glm::min(wMin, p);
		wMax = glm::max(wMax, p);
	}
	*pWorldMin = wMin;
	*pWorldMax = wMax;
	glm::vec3 center = (wMin + wMax) * 0.5f;
	return glm::vec4(center, glm::length(wMax - center));
}

// 画素データ (ミップマップのレベル 0, 1, ... の順に詰めたもの) からテクスチャを作り、m_textures に追加する。
// format は VK_FORMAT_R8G8B8A8_UNORM (1 画素 4 バイト) か、BC1 - BC3 (4x4 画素のブロックごとに 8 か 16 バイト)
bool CMDKScene::CreateTexture(VkFormat format, uint32_t nWidth, uint32_t nHeight, uint32_t nMipCount, const void* pData, VkDeviceSize nDataSize, uint32_t* pnTexture)
{
	// レベルごとのコピーの範囲。データが足りなければ、そこまでのレベルにする
	uint32_t nBlockSize = 0;	// 0 なら圧縮されていない (1 画素 4 バイト)
	if (format == VK_FORMAT_BC1_RGBA_UNORM_BLOCK)
	{
		nBlockSize = 8;
	}
	else if (format == VK_FORMAT_BC2_UNORM_BLOCK || format == VK_FORMAT_BC3_UNORM_BLOCK)
	{
		nBlockSize = 16;
	}
	std::vector<VkBufferImageCopy> regions;
	VkDeviceSize nOffset = 0;
	uint32_t w = nWidth, h = nHeight;
	for (uint32_t level = 0; level < nMipCount; level++)
	{
		VkDeviceSize nSize = (nBlockSize > 0) ? (VkDeviceSize)((w + 3) / 4) * ((h + 3) / 4) * nBlockSize : (VkDeviceSize)w * h * 4;
		if (nOffset + nSize > nDataSize)
		{
			break;
		}
		VkBufferImageCopy region = {};
		region.bufferOffset = nOffset;
		region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, level, 0, 1 };
		region.imageExtent = { w, h, 1 };
		regions.push_back(region);
		nOffset += nSize;
		if (w == 1 && h == 1)
		{
			break;
		}
		w = (std::max)(1u, w / 2);
		h = (std::max)(1u, h / 2);
	}
	if (regions.empty())
	{
		return false;
	}
	uint32_t nLevels = (uint32_t)regions.size();
	MDKTexture texture = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };

	// 画素データをステージングバッファに置いて、GPU 側のイメージにコピーする
	VkBuffer stagingBuffer = VK_NULL_HANDLE;
	VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
	if (!CreateBuffer(nOffset, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, pData, &stagingBuffer, &stagingMemory))
	{
		vkDestroyBuffer(m_context.device, stagingBuffer, NULL);
		vkFreeMemory(m_context.device, stagingMemory, NULL);
		return false;
	}

	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = format;
	imageInfo.extent = { nWidth, nHeight, 1 };
	imageInfo.mipLevels = nLevels;
	imageInfo.arrayLayers = 1;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	bool bResult = vkCreateImage(m_context.device, &imageInfo, NULL, &texture.image) == VK_SUCCESS;

	if (bResult)
	{
		VkMemoryRequirements memReq;
		vkGetImageMemoryRequirements(m_context.device, texture.image, &memReq);
		VkMemoryAllocateInfo allocInfo = {};
		allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
		allocInfo.allocationSize = memReq.size;
		allocInfo.memoryTypeIndex = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
		bResult = vkAllocateMemory(m_context.device, &allocInfo, NULL, &texture.memory) == VK_SUCCESS
			&& vkBindImageMemory(m_context.device, texture.image, texture.memory, 0) == VK_SUCCESS;
	}

	if (bResult)
	{
		VkCommandBuffer commandBuffer = BeginOneTimeCommands();

		VkImageMemoryBarrier barrier = {};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = texture.image;
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, nLevels, 0, 1 };

		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.srcAccessMask = 0;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

		vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, nLevels, regions.data());

		barrier.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
		barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

		EndOneTimeCommands(commandBuffer);
	}

	vkDestroyBuffer(m_context.device, stagingBuffer, NULL);
	vkFreeMemory(m_context.device, stagingMemory, NULL);

	if (bResult)
	{
		VkImageViewCreateInfo viewInfo = {};
		viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
		viewInfo.image = texture.image;
		viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
		viewInfo.format = format;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, nLevels, 0, 1 };
		// デスクリプタセットは物体データのバッファができてから BuildGPUScene で作る
		bResult = vkCreateImageView(m_context.device, &viewInfo, NULL, &texture.view) == VK_SUCCESS;
	}

	// 失敗しても Term で破棄できるように追加しておく
	*pnTexture = (uint32_t)m_textures.size();
	m_textures.push_back(texture);
	return bResult;
}

// GPU 専用のメモリ (DEVICE_LOCAL) にバッファを作り、pData をステージングバッファ経由でコピーする。
// DEVICE_LOCAL のメモリは CPU から直接書けない (書ける環境もあるが当てにしない) ため
bool CMDKScene::CreateDeviceLocalBuffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory)
{
	VkBuffer stagingBuffer = VK_NULL_HANDLE;
	VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
	bool bResult = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, pData, &stagingBuffer, &stagingMemory);

	if (bResult)
	{
		bResult = CreateBuffer(size, usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, NULL, pBuffer, pMemory);
	}

	if (bResult)
	{
		VkCommandBuffer commandBuffer = BeginOneTimeCommands();
		VkBufferCopy region = { 0, 0, size };
		vkCmdCopyBuffer(commandBuffer, stagingBuffer, *pBuffer, 1, &region);
		EndOneTimeCommands(commandBuffer);	// コピーが終わるまで待つので、すぐにステージングバッファを破棄できる
	}

	vkDestroyBuffer(m_context.device, stagingBuffer, NULL);
	vkFreeMemory(m_context.device, stagingMemory, NULL);
	return bResult;
}

// 描画で読む大きなバッファ (頂点・インデックス) を作る。VRAM (DEVICE_LOCAL) に置ければステージングバッファ経由でコピーし、
// VRAM が足りなければメインメモリ (HOST_VISIBLE) に置いて直接書き込む。GPU はメインメモリのバッファも PCIe 経由で読めるので、
// 描画の処理は同じでよい (VRAM より遅くなる)。
// VRAM に置けるかは VK_EXT_memory_budget の予算で判断する。Windows では予算を超えても確保に成功することがあるが、
// そのときはドライバーが VRAM とメインメモリの間でメモリを退避させるので、かえって遅くなったりカクついたりする
bool CMDKScene::CreateGeometryBuffer(const char* pszName, VkDeviceSize size, VkBufferUsageFlags usage, const void* pData, MDKBuffer* pBuffer)
{
	VkDevice device = m_context.device;
	char szLog[256];

	VkBufferCreateInfo bufferInfo = {};
	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.size = size;
	bufferInfo.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(device, &bufferInfo, NULL, &pBuffer->buffer) != VK_SUCCESS)
	{
		pBuffer->buffer = VK_NULL_HANDLE;
		sprintf_s(szLog, "mdkvulkan: failed to create the %s buffer (%.2f GiB)\n", pszName, size / 1073741824.0);
		::OutputDebugStringA(szLog);
		return false;
	}
	VkMemoryRequirements memReq;
	vkGetBufferMemoryRequirements(device, pBuffer->buffer, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;

	// 1. VRAM (予算の中に収まるときだけ)
	bool bDeviceLocal = false;
	uint32_t nType = 0;
	if (FindMemoryTypeIndex(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, &nType) && HasDeviceLocalBudget(nType, memReq.size))
	{
		allocInfo.memoryTypeIndex = nType;
		bDeviceLocal = vkAllocateMemory(device, &allocInfo, NULL, &pBuffer->memory) == VK_SUCCESS;
	}
	// 2. メインメモリ
	if (!bDeviceLocal)
	{
		pBuffer->memory = VK_NULL_HANDLE;
		if (!FindMemoryTypeIndex(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &nType))
		{
			sprintf_s(szLog, "mdkvulkan: the %s buffer (%.2f GiB) does not fit in VRAM and cannot be placed in main memory\n", pszName, size / 1073741824.0);
			::OutputDebugStringA(szLog);
			return false;
		}
		allocInfo.memoryTypeIndex = nType;
		if (vkAllocateMemory(device, &allocInfo, NULL, &pBuffer->memory) != VK_SUCCESS)
		{
			pBuffer->memory = VK_NULL_HANDLE;
			sprintf_s(szLog, "mdkvulkan: failed to allocate the %s buffer (%.2f GiB) in VRAM and main memory\n", pszName, size / 1073741824.0);
			::OutputDebugStringA(szLog);
			return false;
		}
	}
	if (vkBindBufferMemory(device, pBuffer->buffer, pBuffer->memory, 0) != VK_SUCCESS)
	{
		return false;
	}

	if (bDeviceLocal)
	{
		// ステージングバッファ経由でコピーする
		VkBuffer stagingBuffer = VK_NULL_HANDLE;
		VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
		bool bResult = CreateBuffer(size, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, pData, &stagingBuffer, &stagingMemory);
		if (bResult)
		{
			VkCommandBuffer commandBuffer = BeginOneTimeCommands();
			VkBufferCopy region = { 0, 0, size };
			vkCmdCopyBuffer(commandBuffer, stagingBuffer, pBuffer->buffer, 1, &region);
			EndOneTimeCommands(commandBuffer);
		}
		vkDestroyBuffer(device, stagingBuffer, NULL);
		vkFreeMemory(device, stagingMemory, NULL);
		if (!bResult)
		{
			return false;
		}
	}
	else
	{
		// メインメモリなので直接書き込む
		void* pMapped = NULL;
		if (vkMapMemory(device, pBuffer->memory, 0, size, 0, &pMapped) != VK_SUCCESS)
		{
			return false;
		}
		memcpy(pMapped, pData, (size_t)size);
		vkUnmapMemory(device, pBuffer->memory);
		m_nHostBufferBytes += size;
	}

	sprintf_s(szLog, "mdkvulkan: %s buffer %.3f GiB in %s\n", pszName, size / 1073741824.0, bDeviceLocal ? "VRAM" : "main memory");
	::OutputDebugStringA(szLog);
	return true;
}

// nMemoryType のメモリ (VRAM) に size を確保しても予算の中に収まるか。
// 予算は他のプロセスの使用量も考えてドライバーが決めた、このプロセスが使える量。後で作る深度ピラミッドなどの分を残しておく。
// VK_EXT_memory_budget が使えなければ分からないので true を返す (確保に失敗したらメインメモリに置く)
bool CMDKScene::HasDeviceLocalBudget(uint32_t nMemoryType, VkDeviceSize size)
{
	if (!m_context.bMemoryBudget)
	{
		return true;
	}
	const VkDeviceSize RESERVE = 128ull * 1024 * 1024;

	VkPhysicalDeviceMemoryBudgetPropertiesEXT budget = {};
	budget.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT;
	VkPhysicalDeviceMemoryProperties2 properties = {};
	properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2;
	properties.pNext = &budget;
	vkGetPhysicalDeviceMemoryProperties2(m_context.physicalDevice, &properties);

	const uint32_t nHeap = properties.memoryProperties.memoryTypes[nMemoryType].heapIndex;
	const VkDeviceSize nUsage = budget.heapUsage[nHeap];
	const VkDeviceSize nBudget = budget.heapBudget[nHeap];
	const bool bFits = nUsage + size + RESERVE <= nBudget;

	char szLog[256];
	sprintf_s(szLog, "mdkvulkan: VRAM heap %u: budget %.3f GiB, used %.3f GiB, request %.3f GiB -> %s\n", nHeap,
		nBudget / 1073741824.0, nUsage / 1073741824.0, size / 1073741824.0, bFits ? "fits" : "does not fit");
	::OutputDebugStringA(szLog);
	return bFits;
}

void CMDKScene::DestroyBuffer(MDKBuffer* pBuffer)
{
	vkDestroyBuffer(m_context.device, pBuffer->buffer, NULL);
	vkFreeMemory(m_context.device, pBuffer->memory, NULL);
	pBuffer->buffer = VK_NULL_HANDLE;
	pBuffer->memory = VK_NULL_HANDLE;
}

// glTF ファイル (bResource なら mdkgltf.dll のリソース) を CMDKglTF に読み、モデル nModel にする。
// 読めなければ、そのモデルが追加したスキンのデータを取り除いて false を返す (モデルは bLoaded = false のまま)
bool CMDKScene::LoadModel(int nModel, const TCHAR* pszFile, bool bResource)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();
	MDKModel& model = m_models[nModel];
	const size_t nShapes = m_skinShapes.size();
	const size_t nSource = m_skinSource.size();
	const size_t nJoints = m_jointMatrices.size();

	if ((bResource ? pglTF->LoadglTFResource(pszFile) : pglTF->LoadglTF(pszFile)))
	{
		model.nglTFModel = pglTF->GetSelectedModel();
		if (LoadglTFModel(nModel))
		{
			return true;
		}
	}
	model.items.clear();
	model.bLoaded = false;
	model.nglTFModel = -1;
	model.nodeVisible.clear();
	model.nodeParent.clear();
	model.nodeOrder.clear();
	model.skinJointFirst.clear();
	m_skinShapes.resize(nShapes);
	m_skinSource.resize(nSource);
	m_jointMatrices.resize(nJoints);
	m_jointWorlds.resize(nJoints);
	return false;
}

// CMDKglTF で選んでいる glTF (モデル nModel) から、描画単位と頂点・インデックスとテクスチャを作る。
// glTF の頂点データ (GetVertexData) は共通の頂点バッファに 1 回だけ入れ、それを使う primitive は vertexOffset で参照する
bool CMDKScene::LoadglTFModel(int nModel)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();
	MDKModel* pModel = &m_models[nModel];

	// 頂点データを 位置(3), 法線(3), UV(2) の並びにする (ない要素は 0)
	int nVertexDataCount = pglTF->GetVertexDataCount();
	std::vector<float> vertices;
	std::vector<int32_t> vertexOffset(nVertexDataCount);
	std::vector<MDKglTFVertexData> vertexData(nVertexDataCount);
	for (int i = 0; i < nVertexDataCount; i++)
	{
		MDKglTFVertexData& src = vertexData[i];
		if (!pglTF->GetVertexData(i, &src))
		{
			return false;
		}
		vertexOffset[i] = (int32_t)((m_vertexData.size() + vertices.size()) / 8);
		size_t nStart = vertices.size();
		vertices.resize(nStart + (size_t)src.nVertexCount * 8, 0.0f);
		for (unsigned int v = 0; v < src.nVertexCount; v++)
		{
			float* p = &vertices[nStart + (size_t)v * 8];
			memcpy(p, &src.pPositions[v * 3], sizeof(float) * 3);
			if (src.pNormals != NULL)
			{
				memcpy(p + 3, &src.pNormals[v * 3], sizeof(float) * 3);
			}
			if (src.pTexCoords != NULL)
			{
				memcpy(p + 6, &src.pTexCoords[v * 2], sizeof(float) * 2);
			}
		}
	}

	// 全 primitive のインデックスを 1 つにまとめ、形状 (インデックスデータと頂点データの組み合わせ) ごとの開始位置と範囲 (AABB) を覚えておく。
	// 同じ形状は 1 回だけ入れるので、同じメッシュを使うノードも、同じ accessor を使う別々のメッシュも、同じ範囲を描く
	struct PrimitiveInfo
	{
		uint32_t nFirstIndex;
		glm::vec3 vMin;
		glm::vec3 vMax;
	};
	std::vector<uint32_t> indices;
	std::map<std::pair<int, int>, PrimitiveInfo> primitiveInfo;		// (nIndexData, nVertexData) -> 範囲
	for (int i = 0; i < pglTF->GetMeshCount(); i++)
	{
		MDKglTFMesh mesh;
		if (!pglTF->GetMesh(i, &mesh))
		{
			return false;
		}
		for (unsigned int j = 0; j < mesh.nPrimitiveCount; j++)
		{
			const MDKglTFPrimitive& primitive = mesh.pPrimitives[j];
			if (primitive.pIndices == NULL || primitive.nIndexCount == 0)
			{
				continue;
			}
			std::pair<int, int> key(primitive.nIndexData, primitive.nVertexData);
			if (primitiveInfo.find(key) != primitiveInfo.end())
			{
				continue;
			}
			PrimitiveInfo info = { (uint32_t)(m_indexData.size() + indices.size()), glm::vec3(FLT_MAX), glm::vec3(-FLT_MAX) };
			indices.insert(indices.end(), primitive.pIndices, primitive.pIndices + primitive.nIndexCount);
			for (unsigned int k = 0; k < primitive.nIndexCount; k++)
			{
				glm::vec3 p = glm::make_vec3(&primitive.pPositions[primitive.pIndices[k] * 3]);
				info.vMin = glm::min(info.vMin, p);
				info.vMax = glm::max(info.vMax, p);
			}
			primitiveInfo[key] = info;
		}
	}

	// glTF の texture -> m_textures のインデックス。使われている画像だけを、最初に使われたときにテクスチャにする。
	// 同じ画像を使う texture は同じテクスチャにする。読めない画像や、GPU が使えない形式は白 (0 番) にする
	std::map<int, uint32_t> imageTextures;
	auto getTexture = [&](int nglTFTexture) -> uint32_t
	{
		MDKglTFTexture texture;
		if (nglTFTexture < 0 || !pglTF->GetTexture(nglTFTexture, &texture) || texture.nImage < 0)
		{
			return 0;
		}
		auto it = imageTextures.find(texture.nImage);
		if (it != imageTextures.end())
		{
			return it->second;
		}

		uint32_t nResult = 0;
		MDKglTFImage image;
		if (pglTF->GetImage(texture.nImage, &image) && image.pData != NULL)
		{
			VkFormat format = VK_FORMAT_UNDEFINED;
			switch (image.format)
			{
			case MDKGLTF_IMAGE_RGBA8:
				format = VK_FORMAT_R8G8B8A8_UNORM;
				break;
			case MDKGLTF_IMAGE_BC1:
				format = m_context.bTextureCompressionBC ? VK_FORMAT_BC1_RGBA_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
				break;
			case MDKGLTF_IMAGE_BC2:
				format = m_context.bTextureCompressionBC ? VK_FORMAT_BC2_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
				break;
			case MDKGLTF_IMAGE_BC3:
				format = m_context.bTextureCompressionBC ? VK_FORMAT_BC3_UNORM_BLOCK : VK_FORMAT_UNDEFINED;
				break;
			default:
				break;
			}
			uint32_t nCreated = 0;
			if (format != VK_FORMAT_UNDEFINED
				&& CreateTexture(format, image.nWidth, image.nHeight, image.nMipCount, image.pData, image.nDataSize, &nCreated))
			{
				nResult = nCreated;
			}
		}
		imageTextures[texture.nImage] = nResult;
		return nResult;
	};

	// スキン : 使える skin ごとに joint 行列の位置 (全モデルの joint 行列の続き) を決め、読み込んだときのポーズの joint 行列を求めておく。
	// スキン付きの形状は、ノードをたどってスキン付きの primitive が見つかったときに作る
	std::vector<uint32_t>& skinJointFirst = pModel->skinJointFirst;
	skinJointFirst.clear();
	uint32_t nJointTotal = (uint32_t)m_jointMatrices.size();
	for (int s = 0; s < pglTF->GetSkinCount(); s++)
	{
		MDKglTFSkin skin;
		bool bValid = pglTF->GetSkin(s, &skin) && skin.nJointCount > 0;
		skinJointFirst.push_back(bValid ? nJointTotal : UINT32_MAX);
		nJointTotal += bValid ? skin.nJointCount : 0;
	}
	m_jointMatrices.resize(nJointTotal, glm::mat4(1.0f));
	m_jointWorlds.resize(nJointTotal, glm::mat4(1.0f));
	UpdateSkinMatrices(nModel);
	std::map<std::pair<int, int>, int> skinShapeIndex;		// (頂点データ, skin) -> m_skinShapes のインデックス (使えなければ -1)

	// アニメーションで動く可能性のあるノード : どれかのアニメーションが動かすノードと、その子孫 (MSFT_lod の LOD ノードも)
	std::vector<bool> animated(pglTF->GetNodeCount(), false);
	{
		std::vector<int> work;
		for (int a = 0; a < pglTF->GetAnimationCount(); a++)
		{
			MDKglTFAnimation animation;
			if (pglTF->GetAnimation(a, &animation))
			{
				for (unsigned int c = 0; c < animation.nChannelCount; c++)
				{
					work.push_back(animation.pChannels[c].nNode);
				}
			}
		}
		while (!work.empty())
		{
			int n = work.back();
			work.pop_back();
			MDKglTFNode node;
			if (n < 0 || n >= (int)animated.size() || animated[n] || !pglTF->GetNode(n, &node))
			{
				continue;
			}
			animated[n] = true;
			work.insert(work.end(), node.pChildren, node.pChildren + node.nChildCount);
			work.insert(work.end(), node.pLods, node.pLods + node.nLodCount);
		}
	}

	// シーンのルートからノードをたどり、メッシュを持つノードの primitive を描画の単位にする。
	// MSFT_lod のノード (extras に MSFT_screencoverage があるもの) は LOD グループにする。
	// MSFT_lod の仕様は LOD ノードの子の扱いを決めていないので、LOD ノードに子があるかどうかで次のどちらかにする
	//   部分木の置き換え (LOD ノードに子があるか、元のノードにメッシュがないとき。Babylon.js と同じ) :
	//     LOD 0 はそのノードと子孫、LOD 1, 2, ... は ids のノードと子孫で、元のノードと入れ替えて描く。
	//     LOD グループの中にある MSFT_lod は使わない (LOD 0 だけを描く)
	//   メッシュだけの置き換え (元のノードにメッシュがあり、どの LOD ノードにも子がないとき。mdklod の出力) :
	//     LOD 0 はそのノードのメッシュ、LOD 1, 2, ... は ids のノードのメッシュ。
	//     子ノードは LOD グループに入れずに描き、子ノードの MSFT_lod はそれぞれ別の LOD グループにする
	// LOD のレベルの数は「LOD ノードの数 + 1」と「MSFT_screencoverage の値の数」の小さい方
	struct StackEntry
	{
		int nNode;
		int nLodGroup;			// LOD グループの番号 (入っていなければ -1)
		int nLodLevel;
		int nParent;			// たどってきた親 (子ノードは親、LOD ノードは元のノード。ルートは -1)
	};
	struct LodGroup
	{
		std::vector<float> coverages;	// LOD 0, 1, ... を使い始める画面占有率
	};
	std::vector<LodGroup> lodGroups;
	std::vector<int> itemGroups;			// items と同じ並びで、LOD グループの番号 (-1 は入っていない)
	std::vector<int> itemLevels;
	std::vector<MDKDrawItem> items;
	glm::vec3 modelMin(FLT_MAX);			// モデル全体の範囲 (LOD 0 と LOD のない物体)
	glm::vec3 modelMax(-FLT_MAX);
	std::vector<StackEntry> stack;
	for (int i = pglTF->GetRootNodeCount() - 1; i >= 0; i--)
	{
		stack.push_back({ pglTF->GetRootNode(i), -1, 0, -1 });
	}
	std::vector<bool> visited(pglTF->GetNodeCount(), false);
	// ノード単位の表示 : 初めはファイルの KHR_node_visibility の値。たどった親と順番を覚えておく
	std::vector<bool> nodeVisible(pglTF->GetNodeCount(), true);
	std::vector<int> nodeParent(pglTF->GetNodeCount(), -1);
	std::vector<int> nodeOrder;
	for (int i = 0; i < pglTF->GetNodeCount(); i++)
	{
		MDKglTFNode node;
		if (pglTF->GetNode(i, &node))
		{
			nodeVisible[i] = node.bVisible;
		}
	}
	while (!stack.empty())
	{
		StackEntry entry = stack.back();
		stack.pop_back();
		int nNode = entry.nNode;
		MDKglTFNode node;
		if (nNode < 0 || nNode >= (int)visited.size() || visited[nNode] || !pglTF->GetNode(nNode, &node))
		{
			continue;
		}
		visited[nNode] = true;
		nodeParent[nNode] = entry.nParent;
		nodeOrder.push_back(nNode);

		// 子ノードを入れる LOD グループ (メッシュだけの置き換えでは、このノードの LOD グループに入れない)
		int nChildLodGroup = entry.nLodGroup;
		int nChildLodLevel = entry.nLodLevel;
		if (entry.nLodGroup < 0 && node.nLodCount > 0 && node.nScreenCoverageCount > 0)
		{
			// 新しい LOD グループ。このノードが LOD 0 で、LOD 1, 2, ... のノードは後でたどる
			LodGroup group;
			unsigned int nLevels = (std::min)(node.nLodCount + 1, node.nScreenCoverageCount);
			group.coverages.assign(node.pScreenCoverages, node.pScreenCoverages + nLevels);
			entry.nLodGroup = (int)lodGroups.size();
			entry.nLodLevel = 0;
			lodGroups.push_back(group);
			bool bMeshOnly = node.nMesh >= 0;	// メッシュのないノードの LOD は、子孫をまとめて置き換えるもの
			for (int nLevel = (int)nLevels - 1; nLevel >= 1; nLevel--)
			{
				MDKglTFNode lod;
				if (pglTF->GetNode(node.pLods[nLevel - 1], &lod) && lod.nChildCount > 0)
				{
					bMeshOnly = false;
				}
				stack.push_back({ node.pLods[nLevel - 1], entry.nLodGroup, nLevel, nNode });
			}
			nChildLodGroup = bMeshOnly ? -1 : entry.nLodGroup;
			nChildLodLevel = 0;
		}
		for (int c = (int)node.nChildCount - 1; c >= 0; c--)
		{
			stack.push_back({ node.pChildren[c], nChildLodGroup, nChildLodLevel, nNode });
		}

		MDKglTFMesh mesh;
		if (node.nMesh < 0 || !pglTF->GetMesh(node.nMesh, &mesh))
		{
			continue;
		}
		for (unsigned int j = 0; j < mesh.nPrimitiveCount; j++)
		{
			const MDKglTFPrimitive& primitive = mesh.pPrimitives[j];
			if (primitive.pIndices == NULL || primitive.nIndexCount == 0)
			{
				continue;	// 三角形以外 (点や線) は描かない
			}

			const PrimitiveInfo& info = primitiveInfo[std::make_pair(primitive.nIndexData, primitive.nVertexData)];
			MDKglTFMaterial material;
			bool bMaterial = primitive.nMaterial >= 0 && pglTF->GetMaterial(primitive.nMaterial, &material);
			bool bTransparent = bMaterial && material.alphaMode == MDKGLTF_ALPHA_BLEND;
			if (bTransparent && material.baseColorFactor[3] <= 0.0f)
			{
				continue;	// 完全に透明な物体は描かない
			}

			MDKDrawItem item;
			item.nVertexOffset = vertexOffset[primitive.nVertexData];
			item.nFirstIndex = info.nFirstIndex;
			item.nIndexCount = primitive.nIndexCount;
			item.nTexture = 0;	// テクスチャがなければ白
			item.Model = m_World * glm::make_mat4(node.worldMatrix);	// シーンの配置を掛けてワールド座標にする
			item.BaseColor = glm::vec4(1.0f);
			item.bTransparent = bTransparent;
			if (bMaterial)
			{
				item.BaseColor = glm::make_vec4(material.baseColorFactor);
				if (!bTransparent)
				{
					item.BaseColor.w = 1.0f;	// alphaMode が BLEND でなければ、不透明度は使わない
				}
				// 頂点の UV は TEXCOORD_0 だけを読んでいるので、ほかの UV を使うテクスチャは使わない
				if (primitive.pTexCoords != NULL && material.nBaseColorTexCoord == 0)
				{
					item.nTexture = getTexture(material.nBaseColorTexture);
				}
			}
			// スキン付きの primitive は、skin.comp が動かした頂点 (glTF のモデル座標) を描く。
			// glTF の決まりどおり、メッシュのノードの変換は使わない (joint の変換だけで位置が決まる)
			int nSkinShape = -1;
			if (node.nSkin >= 0 && node.nSkin < (int)skinJointFirst.size() && skinJointFirst[node.nSkin] != UINT32_MAX
				&& primitive.pJoints != NULL && primitive.pWeights != NULL)
			{
				std::pair<int, int> key(primitive.nVertexData, node.nSkin);
				auto itShape = skinShapeIndex.find(key);
				if (itShape != skinShapeIndex.end())
				{
					nSkinShape = itShape->second;
				}
				else
				{
					nSkinShape = AddSkinShape(nModel, vertexData[primitive.nVertexData], primitive.nVertexData, node.nSkin, vertexOffset[primitive.nVertexData]);
					skinShapeIndex[key] = nSkinShape;
				}
			}
			item.nSkinShape = nSkinShape;

			glm::vec3 wMin, wMax;
			if (nSkinShape >= 0)
			{
				// 境界球は頂点データ全体の、今のポーズの範囲 (この primitive が使う頂点だけより大きいことがある)
				const MDKSkinShape& shape = m_skinShapes[nSkinShape];
				item.Model = m_World;
				item.Sphere = shape.Sphere;
				wMin = shape.vWorldMin;
				wMax = shape.vWorldMax;
			}
			else
			{
				item.Sphere = ComputeSphere(info.vMin, info.vMax, item.Model, &wMin, &wMax);
			}
			if (entry.nLodLevel == 0)
			{
				modelMin = glm::min(modelMin, wMin);
				modelMax = glm::max(modelMax, wMax);
			}
			item.LodSphere = item.Sphere;
			// スキン付きの物体は、joint が動けば境界球が変わるので、動く物体として扱う
			item.nAnimatedNode = (animated[nNode] || nSkinShape >= 0) ? nNode : -1;
			item.vLocalMin = info.vMin;
			item.vLocalMax = info.vMax;
			item.Lod = glm::vec4(0.0f, -1.0f, 0.0f, 0.0f);
			item.nNode = nNode;
			items.push_back(item);
			itemGroups.push_back(entry.nLodGroup);
			itemLevels.push_back(entry.nLodLevel);
		}
	}

	if (items.empty())
	{
		return false;
	}

	// LOD グループの境界球 (LOD 0 の物体をすべて囲む球。LOD 0 に物体がなければ全レベルの物体) を求め、
	// 物体ごとに描く画面占有率の範囲を決める。どのレベルも同じ境界球で判定するので、グループ全体が一緒に切り替わる。
	// LOD n は coverages[n] 以上 coverages[n - 1] 未満 (LOD 0 は上限なし) のときに描く
	// グループが多いと全物体を毎回調べるのは遅い (15 万グループ x 55 万物体で約 4 分) ので、先にグループごとの物体の番号を集めておく
	std::vector<std::vector<size_t>> groupItems(lodGroups.size());
	for (size_t i = 0; i < items.size(); i++)
	{
		if (itemGroups[i] >= 0)
		{
			groupItems[itemGroups[i]].push_back(i);
		}
	}
	for (int nGroup = 0; nGroup < (int)lodGroups.size(); nGroup++)
	{
		bool bHasLevel0 = false;
		for (size_t i : groupItems[nGroup])
		{
			if (itemLevels[i] == 0)
			{
				bHasLevel0 = true;
				break;
			}
		}
		auto isBoundItem = [&](size_t i) { return !bHasLevel0 || itemLevels[i] == 0; };
		glm::vec3 vMin(FLT_MAX), vMax(-FLT_MAX);
		for (size_t i : groupItems[nGroup])
		{
			if (isBoundItem(i))
			{
				glm::vec3 c(items[i].Sphere);
				vMin = glm::min(vMin, c - glm::vec3(items[i].Sphere.w));
				vMax = glm::max(vMax, c + glm::vec3(items[i].Sphere.w));
			}
		}
		glm::vec3 center = (vMin + vMax) * 0.5f;
		float fRadius = 0.0f;
		for (size_t i : groupItems[nGroup])
		{
			if (isBoundItem(i))
			{
				fRadius = (std::max)(fRadius, glm::length(glm::vec3(items[i].Sphere) - center) + items[i].Sphere.w);
			}
		}
		const std::vector<float>& coverages = lodGroups[nGroup].coverages;
		for (size_t i : groupItems[nGroup])
		{
			int nLevel = itemLevels[i];
			items[i].LodSphere = glm::vec4(center, fRadius);
			items[i].Lod = glm::vec4(coverages[nLevel], (nLevel == 0) ? -1.0f : coverages[nLevel - 1], (float)nLevel, 0.0f);
		}
	}

	// 成功したときだけ共通のバッファに追加する
	m_vertexData.insert(m_vertexData.end(), vertices.begin(), vertices.end());
	m_indexData.insert(m_indexData.end(), indices.begin(), indices.end());
	pModel->items = items;
	pModel->nodeVisible = nodeVisible;
	pModel->nodeParent = nodeParent;
	pModel->nodeOrder = nodeOrder;
	pModel->vMin = modelMin;
	pModel->vMax = modelMax;
	pModel->bLoaded = true;
	return true;
}

// モデル nModel (CMDKglTF で選んでいるモデル) の頂点データ nVertexData を skin nSkin で動かす形状を m_skinShapes に追加する。
// skin.comp が読む元の頂点を m_skinSource に追加し、joint ごとの範囲を求める。
// ウェイトのある joint の番号が skin の joint の数を超える頂点があれば、スキンを使わない (-1 を返す)
int CMDKScene::AddSkinShape(int nModel, const MDKglTFVertexData& vertex, int nVertexData, int nSkin, int32_t nBaseVertexOffset)
{
	MDKglTFSkin skin;
	if (vertex.pJoints == NULL || vertex.pWeights == NULL || !CMDKglTF::GetInstance()->GetSkin(nSkin, &skin) || skin.nJointCount == 0)
	{
		return -1;
	}
	for (size_t k = 0; k < (size_t)vertex.nVertexCount * 4; k++)
	{
		if (vertex.pWeights[k] != 0.0f && vertex.pJoints[k] >= skin.nJointCount)
		{
			return -1;
		}
	}

	MDKSkinShape shape;
	shape.nModel = nModel;
	shape.nVertexData = nVertexData;
	shape.nSkin = nSkin;
	shape.nBaseVertexOffset = nBaseVertexOffset;
	shape.nSourceFirst = (uint32_t)(m_skinSource.size() / SKIN_SOURCE_WORDS);
	shape.nDestFirst = m_skinShapes.empty() ? 0 : m_skinShapes.back().nDestFirst + m_skinShapes.back().nVertexCount;
	shape.nVertexCount = vertex.nVertexCount;
	// 最後の 1 つは、ウェイトのない (skin.comp が動かさない) 頂点の範囲
	shape.jointMin.assign(skin.nJointCount + 1, glm::vec3(FLT_MAX));
	shape.jointMax.assign(skin.nJointCount + 1, glm::vec3(-FLT_MAX));

	size_t nStart = m_skinSource.size();
	m_skinSource.resize(nStart + (size_t)vertex.nVertexCount * SKIN_SOURCE_WORDS, 0);
	for (unsigned int v = 0; v < vertex.nVertexCount; v++)
	{
		uint32_t* pDst = &m_skinSource[nStart + (size_t)v * SKIN_SOURCE_WORDS];
		const glm::vec3 position = glm::make_vec3(&vertex.pPositions[v * 3]);
		memcpy(pDst, &vertex.pPositions[v * 3], sizeof(float) * 3);
		if (vertex.pNormals != NULL)
		{
			memcpy(pDst + 3, &vertex.pNormals[v * 3], sizeof(float) * 3);
		}
		memcpy(pDst + 6, &vertex.pWeights[v * 4], sizeof(float) * 4);

		// ウェイトが 0 の joint の番号は使わないので 0 にする (skin の joint の数を超えていてもよいように)
		uint32_t joints[4];
		float fSum = 0.0f;
		for (int c = 0; c < 4; c++)
		{
			const float w = vertex.pWeights[v * 4 + c];
			joints[c] = (w != 0.0f) ? vertex.pJoints[v * 4 + c] : 0;
			fSum += w;
			if (w > 0.0f)
			{
				glm::vec3 p = glm::vec3(glm::make_mat4(&skin.pInverseBindMatrices[joints[c] * 16]) * glm::vec4(position, 1.0f));
				shape.jointMin[joints[c]] = glm::min(shape.jointMin[joints[c]], p);
				shape.jointMax[joints[c]] = glm::max(shape.jointMax[joints[c]], p);
			}
		}
		pDst[10] = joints[0] | (joints[1] << 16);
		pDst[11] = joints[2] | (joints[3] << 16);
		if (fSum <= 0.0f)
		{
			shape.jointMin[skin.nJointCount] = glm::min(shape.jointMin[skin.nJointCount], position);
			shape.jointMax[skin.nJointCount] = glm::max(shape.jointMax[skin.nJointCount], position);
		}
	}

	UpdateSkinBounds(shape);
	m_skinShapes.push_back(shape);
	return (int)m_skinShapes.size() - 1;
}

// モデル nModel (CMDKglTF で選んでいるモデル) のノードの今のワールド行列から、そのモデルの全 skin の joint 行列を求める
void CMDKScene::UpdateSkinMatrices(int nModel)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();
	const std::vector<uint32_t>& skinJointFirst = m_models[nModel].skinJointFirst;
	for (int s = 0; s < (int)skinJointFirst.size(); s++)
	{
		const uint32_t nFirst = skinJointFirst[s];
		MDKglTFSkin skin;
		if (nFirst == UINT32_MAX || !pglTF->GetSkin(s, &skin))
		{
			continue;
		}
		for (unsigned int j = 0; j < skin.nJointCount; j++)
		{
			glm::mat4 World(1.0f);
			MDKglTFNode node;
			if (pglTF->GetNode(skin.pJoints[j], &node))
			{
				World = glm::make_mat4(node.worldMatrix);
			}
			m_jointMatrices[nFirst + j] = World * glm::make_mat4(&skin.pInverseBindMatrices[j * 16]);
			m_jointWorlds[nFirst + j] = m_World * World;
		}
	}
}

// 今の joint のワールド行列 (m_jointWorlds) で、スキン付きの形状の範囲と境界球を求める。
// 頂点は joint 行列で動かした位置の重み付きの平均なので、joint ごとの範囲を動かした範囲を合わせたものの中に入る
void CMDKScene::UpdateSkinBounds(MDKSkinShape& shape) const
{
	const uint32_t nFirst = m_models[shape.nModel].skinJointFirst[shape.nSkin];
	const size_t nJoints = shape.jointMin.size() - 1;
	glm::vec3 wMin(FLT_MAX), wMax(-FLT_MAX);
	for (size_t j = 0; j <= nJoints; j++)
	{
		if (shape.jointMin[j].x > shape.jointMax[j].x)
		{
			continue;	// この joint で動く頂点はない
		}
		glm::vec3 jMin, jMax;
		ComputeSphere(shape.jointMin[j], shape.jointMax[j], (j < nJoints) ? m_jointWorlds[nFirst + j] : m_World, &jMin, &jMax);
		wMin = glm::min(wMin, jMin);
		wMax = glm::max(wMax, jMax);
	}
	if (wMin.x > wMax.x)
	{
		wMin = wMax = glm::vec3(m_World[3]);	// 頂点がない
	}
	shape.vWorldMin = wMin;
	shape.vWorldMax = wMax;
	glm::vec3 center = (wMin + wMax) * 0.5f;
	shape.Sphere = glm::vec4(center, glm::length(wMax - center));
}

// 全モデルの描画単位を GPU の物体データにする。形状 (頂点の開始位置・インデックスの範囲) とテクスチャが同じ物体は
// 1 つの間接描画コマンドにまとめ、そのインスタンスとして描く。間接描画コマンドはテクスチャの順に並べる。
// 頂点・インデックス・物体データ・間接描画コマンド・インスタンス・見えていたかのバッファを作る
bool CMDKScene::BuildGPUScene()
{
	// 間接描画コマンド 1 つ分 (形状とテクスチャの組み合わせ)
	struct DrawGroup
	{
		uint32_t nTexture;
		int32_t nVertexOffset;
		uint32_t nFirstIndex;
		uint32_t nIndexCount;
		bool bTransparent;
		std::vector<GPUObject> objects;
		std::vector<const MDKDrawItem*> items;	// objects と同じ並びの、元の描画単位
	};
	// スキン用の部分 (skin.comp が書く頂点) を頂点バッファの最後に置き、元の頂点をコピーしておく (UV は書き換えない)。
	// skin.comp は storage buffer として書くので、開始位置を 8 頂点 (256 バイト。minStorageBufferOffsetAlignment の最大値) にそろえる
	m_nSkinDestVertex = 0;
	m_nSkinDestCount = 0;
	if (!m_skinShapes.empty())
	{
		const size_t nStart = (m_vertexData.size() / VERTEX_FLOATS + 7) / 8 * 8;
		m_nSkinDestVertex = (uint32_t)nStart;
		m_nSkinDestCount = m_skinShapes.back().nDestFirst + m_skinShapes.back().nVertexCount;
		m_vertexData.resize((nStart + m_nSkinDestCount) * VERTEX_FLOATS, 0.0f);
		for (const MDKSkinShape& shape : m_skinShapes)
		{
			memcpy(&m_vertexData[(nStart + shape.nDestFirst) * VERTEX_FLOATS], &m_vertexData[(size_t)shape.nBaseVertexOffset * VERTEX_FLOATS],
				sizeof(float) * VERTEX_FLOATS * shape.nVertexCount);
		}
		for (MDKModel& model : m_models)
		{
			for (MDKDrawItem& item : model.items)
			{
				if (item.nSkinShape >= 0)
				{
					item.nVertexOffset = (int32_t)(m_nSkinDestVertex + m_skinShapes[item.nSkinShape].nDestFirst);
				}
			}
		}
	}

	typedef std::tuple<uint32_t, int32_t, uint32_t, uint32_t> GroupKey;
	std::map<GroupKey, uint32_t> groupIndex;
	std::vector<DrawGroup> groups;
	for (int nType = 0; nType < (int)m_models.size(); nType++)
	{
		const MDKModel& model = m_models[nType];
		if (!model.bLoaded)
		{
			continue;
		}
		for (const MDKDrawItem& item : model.items)
		{
			uint32_t nGroup = (uint32_t)groups.size();
			if (!item.bTransparent)	// 半透明の物体は 1 つずつ並べ替えて描くので、まとめない
			{
				GroupKey key = std::make_tuple(item.nTexture, item.nVertexOffset, item.nFirstIndex, item.nIndexCount);
				nGroup = groupIndex.insert(std::make_pair(key, nGroup)).first->second;
			}
			if (nGroup == (uint32_t)groups.size())
			{
				groups.push_back({ item.nTexture, item.nVertexOffset, item.nFirstIndex, item.nIndexCount, item.bTransparent });
			}
			GPUObject object;
			object.M = item.Model;
			object.BaseColor = item.BaseColor;
			object.Sphere = item.Sphere;
			object.Draw = glm::uvec4(0, 0, (uint32_t)nType, item.nIndexCount);	// x, y は下で決める
			object.LodSphere = item.LodSphere;
			object.Lod = item.Lod;
			object.Lod.w = item.bTransparent ? 1.0f : 0.0f;
			groups[nGroup].objects.push_back(object);
			groups[nGroup].items.push_back(&item);
		}
	}
	if (groups.empty() || m_vertexData.empty() || m_indexData.empty())
	{
		return false;
	}

	// 不透明の物体はテクスチャごとに 1 回の間接描画で描けるように、テクスチャの順に並べる (同じテクスチャの中では見つかった順)。
	// 半透明の物体はその後ろに置く (描く順番は Draw で決める)
	std::stable_sort(groups.begin(), groups.end(), [](const DrawGroup& a, const DrawGroup& b)
		{ return std::make_pair(a.bTransparent, a.nTexture) < std::make_pair(b.bTransparent, b.nTexture); });

	// 物体はコマンドの順に並べる。コマンドのインスタンスの物体番号は、インスタンスのバッファの
	// [そのコマンドの最初の物体の位置, + 物体の数) に書く (late パスは物体数だけ後ろ)
	std::vector<GPUObject> objects;
	std::vector<VkDrawIndexedIndirectCommand> commands(groups.size());
	m_batches.clear();
	m_transparentDraws.clear();
	m_animatedObjects.clear();
	m_animatedTransforms.clear();
	m_transparentAnimated.clear();
	m_objectNodes.clear();
	for (uint32_t g = 0; g < (uint32_t)groups.size(); g++)
	{
		DrawGroup& group = groups[g];
		uint32_t nFirstSlot = (uint32_t)objects.size();
		for (size_t k = 0; k < group.objects.size(); k++)
		{
			GPUObject& object = group.objects[k];
			object.Draw.x = g;
			object.Draw.y = nFirstSlot;
			const MDKDrawItem& item = *group.items[k];
			if (item.nAnimatedNode >= 0)
			{
				if (group.bTransparent)
				{
					// 半透明の物体は 1 つのコマンドに 1 つだけ
					m_transparentAnimated.resize(groups.size(), -1);
					m_transparentAnimated[g] = (int)m_animatedObjects.size();
				}
				m_animatedObjects.push_back({ (uint32_t)objects.size(), (int)object.Draw.z, item.nAnimatedNode, item.vLocalMin, item.vLocalMax, group.bTransparent, item.nSkinShape });
				m_animatedTransforms.push_back({ object.M, object.BaseColor, object.Sphere });
			}
			objects.push_back(object);
			m_objectNodes.push_back(std::make_pair((int)object.Draw.z, item.nNode));
		}
		VkDrawIndexedIndirectCommand& command = commands[g];
		command.indexCount = group.nIndexCount;
		command.instanceCount = 0;			// カリングの compute シェーダーが数える
		command.firstIndex = group.nFirstIndex;
		command.vertexOffset = group.nVertexOffset;
		command.firstInstance = nFirstSlot;

		if (group.bTransparent)
		{
			const GPUObject& object = group.objects[0];
			m_transparentDraws.push_back({ group.nTexture, g, glm::vec3(object.Sphere), glm::determinant(glm::mat3(object.M)) < 0.0f });
			continue;
		}
		if (m_batches.empty() || m_batches.back().nTexture != group.nTexture)
		{
			m_batches.push_back({ group.nTexture, g, 0 });
		}
		m_batches.back().nDrawCount++;
	}
	m_nObjectCount = (uint32_t)objects.size();
	m_nDrawCount = (uint32_t)commands.size();

	// 毎フレームのコピー元 (early, late の順)。late パスのインスタンスは物体数だけ後ろに書く
	std::vector<VkDrawIndexedIndirectCommand> templates(commands);
	for (const VkDrawIndexedIndirectCommand& command : commands)
	{
		VkDrawIndexedIndirectCommand late = command;
		late.firstInstance += m_nObjectCount;
		templates.push_back(late);
	}

	// GPU が毎フレーム読むものは GPU 専用のメモリ (VRAM) に置く。
	// 小さくて GPU が毎フレーム読み書きするバッファ (物体データ、間接描画コマンド、インスタンス、可視判定) を先に作って VRAM を確保し、
	// 大きな頂点とインデックスのバッファは最後に作る (VRAM が足りなければメインメモリに置く。CreateGeometryBuffer)
	if (!CreateDeviceLocalBuffer(objects.size() * sizeof(GPUObject), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, objects.data(),
			&m_objectBuffer.buffer, &m_objectBuffer.memory)
		|| !CreateDeviceLocalBuffer(templates.size() * sizeof(VkDrawIndexedIndirectCommand), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, templates.data(),
			&m_drawTemplateBuffer.buffer, &m_drawTemplateBuffer.memory))
	{
		return false;
	}

	if (!CreateLightBuffer())
	{
		return false;
	}

	// アニメーションで動く物体があれば、物体データの先頭 (MDKObjectTransform) を送るためのバッファを作ってマップしておく
	m_nAnimationCount = 0;
	if (!m_animatedObjects.empty())
	{
		VkDeviceSize nSize = m_animatedTransforms.size() * sizeof(MDKObjectTransform);
		if (!CreateBuffer(nSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
				NULL, &m_animationStaging.buffer, &m_animationStaging.memory)
			|| vkMapMemory(m_context.device, m_animationStaging.memory, 0, nSize, 0, &m_pAnimationStaging) != VK_SUCCESS)
		{
			m_pAnimationStaging = NULL;
			return false;
		}
	}
	// モデルごとのアニメーションの数 (動く物体のないモデルは 0)
	CMDKglTF* pglTF = CMDKglTF::GetInstance();
	for (MDKModel& model : m_models)
	{
		model.nAnimationCount = 0;
	}
	for (const MDKAnimatedObject& object : m_animatedObjects)
	{
		MDKModel& model = m_models[object.nModel];
		if (model.nAnimationCount == 0 && pglTF->SelectModel(model.nglTFModel))
		{
			model.nAnimationCount = pglTF->GetAnimationCount();
		}
	}
	for (const MDKModel& model : m_models)
	{
		m_nAnimationCount = (std::max)(m_nAnimationCount, model.nAnimationCount);
	}

	// 間接描画コマンドは毎フレーム、カリングの前にコピー元からコピーし、カリングの compute シェーダーが instanceCount を数える
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		if (!CreateDeviceLocalBuffer(commands.size() * sizeof(VkDrawIndexedIndirectCommand),
			VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
			&templates[(size_t)i * m_nDrawCount], &m_indirectBuffers[i].buffer, &m_indirectBuffers[i].memory))
		{
			return false;
		}
	}

	// インスタンスの物体番号 (early パスと late パスの分)
	std::vector<uint32_t> instances((size_t)m_nObjectCount * MDK_PASS_COUNT, 0);
	if (!CreateDeviceLocalBuffer(instances.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, instances.data(),
		&m_instanceBuffer.buffer, &m_instanceBuffer.memory))
	{
		return false;
	}

	// 非表示の物体のビット (ノード単位の表示)。カリングの compute シェーダーが毎フレーム読むが小さいので、
	// メインメモリに置いてマップしたままにし、変わったら BeginFrame で書く
	m_hiddenBits.assign((m_nObjectCount + 31) / 32, 0u);
	UpdateHiddenBits();
	if (!CreateBuffer(m_hiddenBits.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT,
			VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, m_hiddenBits.data(), &m_hiddenBuffer.buffer, &m_hiddenBuffer.memory)
		|| vkMapMemory(m_context.device, m_hiddenBuffer.memory, 0, VK_WHOLE_SIZE, 0, &m_pHiddenBuffer) != VK_SUCCESS)
	{
		m_pHiddenBuffer = NULL;
		return false;
	}
	m_bHiddenChanged = false;

	// 前のフレームで見えていたか。最初は 0 なので、最初のフレームは late パスですべて判定する
	std::vector<uint32_t> visibility(m_nObjectCount, 0);
	if (!CreateDeviceLocalBuffer(visibility.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, visibility.data(),
		&m_visibilityBuffer.buffer, &m_visibilityBuffer.memory))
	{
		return false;
	}

	// 頂点とインデックス。描画で読む量が多い頂点を先に VRAM に置く (両方は入らなければインデックスがメインメモリになる)
	// スキン付きの形状があれば、skin.comp が頂点バッファに書く
	const VkBufferUsageFlags vertexUsage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | (m_skinShapes.empty() ? 0 : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
	if (!CreateGeometryBuffer("vertex", m_vertexData.size() * sizeof(float), vertexUsage, m_vertexData.data(), &m_vertexBuffer))
	{
		return false;
	}
	std::vector<float>().swap(m_vertexData);	// CPU 側のコピーはもう要らない
	if (!CreateGeometryBuffer("index", m_indexData.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, m_indexData.data(), &m_indexBuffer))
	{
		return false;
	}
	std::vector<uint32_t>().swap(m_indexData);

	if (!m_skinShapes.empty() && !CreateSkinning())
	{
		return false;
	}

	// 統計は CPU から読むので、CPU から見えるメモリに置いて、マップしたままにする
	GPUCullStats stats = {};
	if (!CreateBuffer(sizeof(GPUCullStats), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &stats, &m_statsBuffer.buffer, &m_statsBuffer.memory)
		|| vkMapMemory(m_context.device, m_statsBuffer.memory, 0, sizeof(GPUCullStats), 0, &m_pStats) != VK_SUCCESS)
	{
		m_pStats = NULL;
		return false;
	}

	// テクスチャごとのデスクリプタセット (SceneUniforms、テクスチャ、物体データ、インスタンスの物体番号、ライト)。
	// 作れなかったテクスチャ (view がない) は描画単位から使われていないので飛ばす
	uint32_t nSets = 0;
	for (const MDKTexture& texture : m_textures)
	{
		nSets += (texture.view != VK_NULL_HANDLE) ? 1 : 0;
	}
	if (nSets == 0 || !CreateDescriptorPool(nSets))
	{
		return false;
	}
	for (MDKTexture& texture : m_textures)
	{
		if (texture.view != VK_NULL_HANDLE && !AllocateDescriptorSet(texture.view, &texture.descriptorSet))
		{
			return false;
		}
	}

	return true;
}

// m_lights をシェーダーの Light の並びにして GPU に置く。シェーダーはワールド座標で計算するので、視点が動いても書き換えない
bool CMDKScene::CreateLightBuffer()
{
	std::vector<GPULight> lights;
	for (const MDKLight& light : m_lights)
	{
		GPULight dst = {};
		dst.ColorIntensity = glm::vec4(glm::make_vec3(light.color), light.intensity);
		dst.PositionRange = glm::vec4(glm::make_vec3(light.position), light.range);
		glm::vec3 direction = glm::make_vec3(light.direction);
		float fLength = glm::length(direction);
		direction = (fLength > 0.0f) ? direction / fLength : glm::vec3(0.0f, 0.0f, -1.0f);	// glTF のライトの向きは -Z
		dst.DirectionType = glm::vec4(direction, (float)light.type);
		// KHR_lights_punctual の円錐の減衰 (inner で 1、outer で 0)
		float fCosOuter = cosf(light.outerConeAngle);
		float fScale = 1.0f / (std::max)(0.001f, cosf(light.innerConeAngle) - fCosOuter);
		dst.Spot = glm::vec4(fScale, -fCosOuter * fScale, 0.0f, 0.0f);
		lights.push_back(dst);
	}
	return CreateDeviceLocalBuffer(lights.size() * sizeof(GPULight), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, lights.data(),
		&m_lightBuffer.buffer, &m_lightBuffer.memory);
}

// スキニング (skin.comp) のバッファ、パイプライン、デスクリプタセットを作る。頂点バッファを作った後に呼ぶ
bool CMDKScene::CreateSkinning()
{
	VkDevice device = m_context.device;

	// 元の頂点は変わらないので VRAM に置く。joint 行列はポーズが変わるたびに CPU で書くので、メインメモリに置いてマップしたままにする
	if (!CreateDeviceLocalBuffer(m_skinSource.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, m_skinSource.data(),
		&m_skinSourceBuffer.buffer, &m_skinSourceBuffer.memory))
	{
		return false;
	}
	std::vector<uint32_t>().swap(m_skinSource);		// CPU 側のコピーはもう要らない
	const VkDeviceSize nJointSize = m_jointMatrices.size() * sizeof(glm::mat4);
	if (!CreateBuffer(nJointSize, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
			m_jointMatrices.data(), &m_jointBuffer.buffer, &m_jointBuffer.memory)
		|| vkMapMemory(device, m_jointBuffer.memory, 0, nJointSize, 0, &m_pJointBuffer) != VK_SUCCESS)
	{
		m_pJointBuffer = NULL;
		return false;
	}

	// skin.comp : 0 元の頂点, 1 joint 行列, 2 頂点バッファのスキン用の部分
	VkDescriptorSetLayoutBinding bindings[3] = {};
	for (uint32_t i = 0; i < 3; i++)
	{
		bindings[i].binding = i;
		bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		bindings[i].descriptorCount = 1;
		bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo setLayoutInfo = {};
	setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	setLayoutInfo.bindingCount = 3;
	setLayoutInfo.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(device, &setLayoutInfo, NULL, &m_skinSetLayout) != VK_SUCCESS)
	{
		return false;
	}
	VkPushConstantRange push = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SkinParams) };
	VkPipelineLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layoutInfo.setLayoutCount = 1;
	layoutInfo.pSetLayouts = &m_skinSetLayout;
	layoutInfo.pushConstantRangeCount = 1;
	layoutInfo.pPushConstantRanges = &push;
	if (vkCreatePipelineLayout(device, &layoutInfo, NULL, &m_skinPipelineLayout) != VK_SUCCESS
		|| !CreateComputePipeline(IDR_SKIN_CSHADER, m_skinPipelineLayout, &m_skinPipeline))
	{
		return false;
	}

	VkDescriptorPoolSize poolSize = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 };
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = 1;
	poolInfo.poolSizeCount = 1;
	poolInfo.pPoolSizes = &poolSize;
	if (vkCreateDescriptorPool(device, &poolInfo, NULL, &m_skinPool) != VK_SUCCESS)
	{
		return false;
	}
	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_skinPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &m_skinSetLayout;
	if (vkAllocateDescriptorSets(device, &allocInfo, &m_skinSet) != VK_SUCCESS)
	{
		m_skinSet = VK_NULL_HANDLE;
		return false;
	}
	const VkDeviceSize nVertexSize = VERTEX_FLOATS * sizeof(float);
	VkDescriptorBufferInfo bufferInfos[3] = {
		{ m_skinSourceBuffer.buffer, 0, VK_WHOLE_SIZE },
		{ m_jointBuffer.buffer, 0, VK_WHOLE_SIZE },
		{ m_vertexBuffer.buffer, m_nSkinDestVertex * nVertexSize, m_nSkinDestCount * nVertexSize },
	};
	VkWriteDescriptorSet writes[3] = {};
	for (uint32_t i = 0; i < 3; i++)
	{
		writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[i].dstSet = m_skinSet;
		writes[i].dstBinding = i;
		writes[i].descriptorCount = 1;
		writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		writes[i].pBufferInfo = &bufferInfos[i];
	}
	vkUpdateDescriptorSets(device, 3, writes, 0, NULL);

	m_bSkinChanged = true;	// 最初のフレームで、読み込んだときのポーズにする
	return true;
}

// joint 行列が変わっていれば、スキン付きの頂点を skin.comp で動かす (BeginFrame から、フェンスを待った後に呼ぶ)
void CMDKScene::Skin(VkCommandBuffer commandBuffer)
{
	if (!m_bSkinChanged || m_skinSet == VK_NULL_HANDLE || m_pJointBuffer == NULL)
	{
		return;
	}
	// 前のフレームの GPU の処理は終わっているので、joint 行列のバッファを直接書き換えてよい
	memcpy(m_pJointBuffer, m_jointMatrices.data(), m_jointMatrices.size() * sizeof(glm::mat4));

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_skinPipeline);
	vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_skinPipelineLayout, 0, 1, &m_skinSet, 0, NULL);
	for (const MDKSkinShape& shape : m_skinShapes)
	{
		SkinParams params = { shape.nSourceFirst, shape.nDestFirst, shape.nVertexCount, m_models[shape.nModel].skinJointFirst[shape.nSkin] };
		vkCmdPushConstants(commandBuffer, m_skinPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
		vkCmdDispatch(commandBuffer, (shape.nVertexCount + SKIN_GROUP_SIZE - 1) / SKIN_GROUP_SIZE, 1, 1);
	}

	// 書いた頂点を、この後の描画で頂点バッファとして読む
	VkMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
	m_bSkinChanged = false;
}

bool CMDKScene::LoadBinary(HINSTANCE hInst, int nResID, char** ppBuf, unsigned int* pnSize)
{
	HRSRC hRes = ::FindResource(hInst, MAKEINTRESOURCE(nResID), RT_RCDATA);
	if (hRes == NULL)
	{
		return false;
	}
	DWORD dwSize = ::SizeofResource(hInst, hRes);
	if (dwSize == 0)
	{
		return false;
	}
	HGLOBAL hMem = ::LoadResource(hInst, hRes);
	if (hMem == NULL)
	{
		return false;
	}
	LPVOID pMem = ::LockResource(hMem);
	if (pMem == NULL)
	{
		return false;
	}

		char* pBuf = new char[dwSize];
	memcpy_s(pBuf, dwSize, pMem, dwSize);
	*ppBuf = pBuf;
	*pnSize = dwSize;

	return true;
}

VkShaderModule CMDKScene::CreateShaderModule(int nResID)
{
	// シェーダーはビルド時に glslc で SPIR-V にコンパイルしてリソースに入れている
	char* pCode = NULL;
	unsigned int nSize = 0;
	if (!LoadBinary(g_hInst, nResID, &pCode, &nSize))
	{
		return VK_NULL_HANDLE;
	}

	VkShaderModuleCreateInfo createInfo = {};
	createInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
	createInfo.codeSize = nSize;
	createInfo.pCode = (const uint32_t*)pCode;
	VkShaderModule shaderModule = VK_NULL_HANDLE;
	if (vkCreateShaderModule(m_context.device, &createInfo, NULL, &shaderModule) != VK_SUCCESS)
	{
		shaderModule = VK_NULL_HANDLE;
	}
	delete[] pCode;

	return shaderModule;
}

bool CMDKScene::CreatePipeline(int nVertResID, int nFragResID)
{
	VkShaderModule vertShader = CreateShaderModule(nVertResID);
	VkShaderModule fragShader = CreateShaderModule(nFragResID);
	if (vertShader == VK_NULL_HANDLE || fragShader == VK_NULL_HANDLE)
	{
		vkDestroyShaderModule(m_context.device, vertShader, NULL);
		vkDestroyShaderModule(m_context.device, fragShader, NULL);
		return false;
	}

	VkPipelineShaderStageCreateInfo stages[2] = {};
	stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
	stages[0].module = vertShader;
	stages[0].pName = "main";
	stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
	stages[1].module = fragShader;
	stages[1].pName = "main";

	// 頂点バッファは 位置(3), 法線(3), UV(2) の順に並んでいる
	VkVertexInputBindingDescription binding = { 0, 8 * sizeof(float), VK_VERTEX_INPUT_RATE_VERTEX };
	VkVertexInputAttributeDescription attributes[3] = {
		{ 0, 0, VK_FORMAT_R32G32B32_SFLOAT, 0 },                 // vertexPosition_modelspace
		{ 1, 0, VK_FORMAT_R32G32_SFLOAT, 6 * sizeof(float) },    // vertexUV
		{ 2, 0, VK_FORMAT_R32G32B32_SFLOAT, 3 * sizeof(float) }, // vertexNormal_modelspace
	};
	VkPipelineVertexInputStateCreateInfo vertexInput = {};
	vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
	vertexInput.vertexBindingDescriptionCount = 1;
	vertexInput.pVertexBindingDescriptions = &binding;
	vertexInput.vertexAttributeDescriptionCount = 3;
	vertexInput.pVertexAttributeDescriptions = attributes;

	VkPipelineInputAssemblyStateCreateInfo inputAssembly = {};
	inputAssembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
	inputAssembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

	// ビューポートとシザーは描画時に設定する
	VkPipelineViewportStateCreateInfo viewportState = {};
	viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
	viewportState.viewportCount = 1;
	viewportState.scissorCount = 1;
	VkDynamicState dynamicStates[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
	VkPipelineDynamicStateCreateInfo dynamicState = {};
	dynamicState.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
	dynamicState.dynamicStateCount = 2;
	dynamicState.pDynamicStates = dynamicStates;

	VkPipelineRasterizationStateCreateInfo rasterization = {};
	rasterization.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
	rasterization.polygonMode = VK_POLYGON_MODE_FILL;
	rasterization.cullMode = VK_CULL_MODE_NONE;
	rasterization.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
	rasterization.lineWidth = 1.0f;

	VkPipelineMultisampleStateCreateInfo multisample = {};
	multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
	multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

	// Enable depth test : Accept fragment if it is closer to the camera than the former one
	VkPipelineDepthStencilStateCreateInfo depthStencil = {};
	depthStencil.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
	depthStencil.depthTestEnable = VK_TRUE;
	depthStencil.depthWriteEnable = VK_TRUE;
	depthStencil.depthCompareOp = VK_COMPARE_OP_LESS;

	VkPipelineColorBlendAttachmentState blendAttachment = {};
	blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
	VkPipelineColorBlendStateCreateInfo colorBlend = {};
	colorBlend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
	colorBlend.attachmentCount = 1;
	colorBlend.pAttachments = &blendAttachment;

	// 描画ごとに変わるモデル行列と色は、物体データ (binding 2) から gl_InstanceIndex で読む
	VkPipelineLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layoutInfo.setLayoutCount = 1;
	layoutInfo.pSetLayouts = &m_descriptorSetLayout;
	bool bResult = vkCreatePipelineLayout(m_context.device, &layoutInfo, NULL, &m_pipelineLayout) == VK_SUCCESS;

	if (bResult)
	{
		VkGraphicsPipelineCreateInfo pipelineInfo = {};
		pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
		pipelineInfo.stageCount = 2;
		pipelineInfo.pStages = stages;
		pipelineInfo.pVertexInputState = &vertexInput;
		pipelineInfo.pInputAssemblyState = &inputAssembly;
		pipelineInfo.pViewportState = &viewportState;
		pipelineInfo.pRasterizationState = &rasterization;
		pipelineInfo.pMultisampleState = &multisample;
		pipelineInfo.pDepthStencilState = &depthStencil;
		pipelineInfo.pColorBlendState = &colorBlend;
		pipelineInfo.pDynamicState = &dynamicState;
		pipelineInfo.layout = m_pipelineLayout;
		pipelineInfo.renderPass = m_context.renderPass;
		pipelineInfo.subpass = 0;
		bResult = vkCreateGraphicsPipelines(m_context.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &m_pipeline) == VK_SUCCESS;

		// 半透明 : 後ろの色と混ぜる。深度は比べるだけで書かない (後ろの半透明の物体を隠さないように)。
		// 物体の中でも奥の面から描くように、裏面だけのパイプラインと表面だけのパイプラインに分ける
		blendAttachment.blendEnable = VK_TRUE;
		blendAttachment.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
		blendAttachment.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		blendAttachment.colorBlendOp = VK_BLEND_OP_ADD;
		blendAttachment.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
		blendAttachment.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
		blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
		depthStencil.depthWriteEnable = VK_FALSE;
		const VkCullModeFlags cullModes[2] = { VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT };
		for (int i = 0; i < 2 && bResult; i++)
		{
			rasterization.cullMode = cullModes[i];
			bResult = vkCreateGraphicsPipelines(m_context.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, &m_transparentPipelines[i]) == VK_SUCCESS;
		}
	}

	vkDestroyShaderModule(m_context.device, vertShader, NULL);
	vkDestroyShaderModule(m_context.device, fragShader, NULL);

	return bResult;
}

bool CMDKScene::CreateDescriptorSetLayout()
{
	// binding 0 : SceneUniforms, binding 1 : myTextureSampler, binding 2 : Objects (物体データ), binding 3 : Instances (インスタンスの物体番号),
	// binding 4 : Lights (ライト)
	VkDescriptorSetLayoutBinding bindings[5] = {};
	bindings[0].binding = 0;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	bindings[0].descriptorCount = 1;
	bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	bindings[1].binding = 1;
	bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[1].descriptorCount = 1;
	bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
	bindings[2].binding = 2;
	bindings[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[2].descriptorCount = 1;
	bindings[2].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
	bindings[3].binding = 3;
	bindings[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[3].descriptorCount = 1;
	bindings[3].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
	bindings[4].binding = 4;
	bindings[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	bindings[4].descriptorCount = 1;
	bindings[4].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = 5;
	layoutInfo.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(m_context.device, &layoutInfo, NULL, &m_descriptorSetLayout) != VK_SUCCESS)
	{
		return false;
	}

	return true;
}

// テクスチャごとにデスクリプタセットを 1 つ使う。テクスチャを作り終えてから、その数で作る
bool CMDKScene::CreateDescriptorPool(uint32_t nSets)
{
	VkDescriptorPoolSize poolSizes[3] = {
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nSets },
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nSets },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * nSets },
	};
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = nSets;
	poolInfo.poolSizeCount = 3;
	poolInfo.pPoolSizes = poolSizes;
	if (vkCreateDescriptorPool(m_context.device, &poolInfo, NULL, &m_descriptorPool) != VK_SUCCESS)
	{
		return false;
	}

	return true;
}

// SceneUniforms、view のテクスチャ、物体データ、インスタンスの物体番号、ライトを参照するデスクリプタセットを作る
bool CMDKScene::AllocateDescriptorSet(VkImageView view, VkDescriptorSet* pDescriptorSet)
{
	VkDescriptorSetAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
	allocInfo.descriptorPool = m_descriptorPool;
	allocInfo.descriptorSetCount = 1;
	allocInfo.pSetLayouts = &m_descriptorSetLayout;
	if (vkAllocateDescriptorSets(m_context.device, &allocInfo, pDescriptorSet) != VK_SUCCESS)
	{
		*pDescriptorSet = VK_NULL_HANDLE;
		return false;
	}

	VkDescriptorBufferInfo bufferInfo = { m_uniformBuffer, 0, sizeof(SceneUniforms) };
	VkDescriptorImageInfo imageInfo = { m_sampler, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
	VkDescriptorBufferInfo objectInfo = { m_objectBuffer.buffer, 0, VK_WHOLE_SIZE };
	VkDescriptorBufferInfo instanceInfo = { m_instanceBuffer.buffer, 0, VK_WHOLE_SIZE };
	VkDescriptorBufferInfo lightInfo = { m_lightBuffer.buffer, 0, VK_WHOLE_SIZE };
	VkWriteDescriptorSet writes[5] = {};
	writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[0].dstSet = *pDescriptorSet;
	writes[0].dstBinding = 0;
	writes[0].descriptorCount = 1;
	writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	writes[0].pBufferInfo = &bufferInfo;
	writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[1].dstSet = *pDescriptorSet;
	writes[1].dstBinding = 1;
	writes[1].descriptorCount = 1;
	writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	writes[1].pImageInfo = &imageInfo;
	writes[2].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[2].dstSet = *pDescriptorSet;
	writes[2].dstBinding = 2;
	writes[2].descriptorCount = 1;
	writes[2].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[2].pBufferInfo = &objectInfo;
	writes[3].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[3].dstSet = *pDescriptorSet;
	writes[3].dstBinding = 3;
	writes[3].descriptorCount = 1;
	writes[3].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[3].pBufferInfo = &instanceInfo;
	writes[4].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
	writes[4].dstSet = *pDescriptorSet;
	writes[4].dstBinding = 4;
	writes[4].descriptorCount = 1;
	writes[4].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
	writes[4].pBufferInfo = &lightInfo;
	vkUpdateDescriptorSets(m_context.device, 5, writes, 0, NULL);

	return true;
}

bool CMDKScene::CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory)
{
	VkBufferCreateInfo bufferInfo = {};
	bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
	bufferInfo.size = size;
	bufferInfo.usage = usage;
	bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	if (vkCreateBuffer(m_context.device, &bufferInfo, NULL, pBuffer) != VK_SUCCESS)
	{
		return false;
	}

	VkMemoryRequirements memReq;
	vkGetBufferMemoryRequirements(m_context.device, *pBuffer, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = FindMemoryType(memReq.memoryTypeBits, properties);
	if (vkAllocateMemory(m_context.device, &allocInfo, NULL, pMemory) != VK_SUCCESS)
	{
		return false;
	}
	vkBindBufferMemory(m_context.device, *pBuffer, *pMemory, 0);

	// pData があればバッファにコピーする (HOST_VISIBLE のメモリのみ)
	if (pData != NULL)
	{
		void* pMapped = NULL;
		if (vkMapMemory(m_context.device, *pMemory, 0, size, 0, &pMapped) != VK_SUCCESS)
		{
			return false;
		}
		memcpy(pMapped, pData, (size_t)size);
		vkUnmapMemory(m_context.device, *pMemory);
	}

	return true;
}

uint32_t CMDKScene::FindMemoryType(uint32_t nTypeBits, VkMemoryPropertyFlags properties)
{
	uint32_t nIndex = 0;
	return FindMemoryTypeIndex(nTypeBits, properties, &nIndex) ? nIndex : 0;
}

// nTypeBits の中で properties を全て持つ最初のメモリの種類。なければ false
bool CMDKScene::FindMemoryTypeIndex(uint32_t nTypeBits, VkMemoryPropertyFlags properties, uint32_t* pnIndex)
{
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_context.physicalDevice, &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if ((nTypeBits & (1u << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
		{
			*pnIndex = i;
			return true;
		}
	}
	return false;
}

VkCommandBuffer CMDKScene::BeginOneTimeCommands()
{
	VkCommandBufferAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
	allocInfo.commandPool = m_context.commandPool;
	allocInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
	allocInfo.commandBufferCount = 1;
	VkCommandBuffer commandBuffer = VK_NULL_HANDLE;
	vkAllocateCommandBuffers(m_context.device, &allocInfo, &commandBuffer);

	VkCommandBufferBeginInfo beginInfo = {};
	beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
	beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
	vkBeginCommandBuffer(commandBuffer, &beginInfo);

	return commandBuffer;
}

void CMDKScene::EndOneTimeCommands(VkCommandBuffer commandBuffer)
{
	vkEndCommandBuffer(commandBuffer);

	VkSubmitInfo submitInfo = {};
	submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
	submitInfo.commandBufferCount = 1;
	submitInfo.pCommandBuffers = &commandBuffer;
	vkQueueSubmit(m_context.queue, 1, &submitInfo, VK_NULL_HANDLE);
	vkQueueWaitIdle(m_context.queue);

	vkFreeCommandBuffers(m_context.device, m_context.commandPool, 1, &commandBuffer);
}

// カリング (cull.comp) と深度ピラミッド作成 (depthreduce.comp) のパイプラインを作る
bool CMDKScene::CreateComputePipelines()
{
	// cull.comp : 0 物体データ, 1 間接描画コマンド, 2 見えていたか, 3 統計, 4 深度ピラミッド, 5 インスタンスの物体番号,
	//            6 CullUniforms, 7 非表示の物体のビット
	VkDescriptorSetLayoutBinding cullBindings[8] = {};
	for (uint32_t i = 0; i < 8; i++)
	{
		cullBindings[i].binding = i;
		cullBindings[i].descriptorType = (i == 4) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
			: (i == 6) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		cullBindings[i].descriptorCount = 1;
		cullBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo setLayoutInfo = {};
	setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	setLayoutInfo.bindingCount = 8;
	setLayoutInfo.pBindings = cullBindings;
	if (vkCreateDescriptorSetLayout(m_context.device, &setLayoutInfo, NULL, &m_cullSetLayout) != VK_SUCCESS)
	{
		return false;
	}

	VkPushConstantRange cullPush = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(CullParams) };
	VkPipelineLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layoutInfo.setLayoutCount = 1;
	layoutInfo.pSetLayouts = &m_cullSetLayout;
	layoutInfo.pushConstantRangeCount = 1;
	layoutInfo.pPushConstantRanges = &cullPush;
	if (vkCreatePipelineLayout(m_context.device, &layoutInfo, NULL, &m_cullPipelineLayout) != VK_SUCCESS
		|| !CreateComputePipeline(IDR_CULL_CSHADER, m_cullPipelineLayout, &m_cullPipeline))
	{
		return false;
	}

	// depthreduce.comp : 0 読むイメージ (前のミップ), 1 書くイメージ (このミップ)
	VkDescriptorSetLayoutBinding reduceBindings[2] = {};
	reduceBindings[0].binding = 0;
	reduceBindings[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	reduceBindings[0].descriptorCount = 1;
	reduceBindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	reduceBindings[1].binding = 1;
	reduceBindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
	reduceBindings[1].descriptorCount = 1;
	reduceBindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	setLayoutInfo.bindingCount = 2;
	setLayoutInfo.pBindings = reduceBindings;
	if (vkCreateDescriptorSetLayout(m_context.device, &setLayoutInfo, NULL, &m_reduceSetLayout) != VK_SUCCESS)
	{
		return false;
	}

	VkPushConstantRange reducePush = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(glm::vec2) };
	layoutInfo.pSetLayouts = &m_reduceSetLayout;
	layoutInfo.pPushConstantRanges = &reducePush;
	if (vkCreatePipelineLayout(m_context.device, &layoutInfo, NULL, &m_reducePipelineLayout) != VK_SUCCESS
		|| !CreateComputePipeline(IDR_DEPTHREDUCE_CSHADER, m_reducePipelineLayout, &m_reducePipeline))
	{
		return false;
	}

	// 深度ピラミッド用のサンプラー : 2x2 テクセルの最大値 (一番奥の深度) を返す (VK_EXT_sampler_filter_minmax)
	VkSamplerReductionModeCreateInfoEXT reductionInfo = {};
	reductionInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_REDUCTION_MODE_CREATE_INFO_EXT;
	reductionInfo.reductionMode = VK_SAMPLER_REDUCTION_MODE_MAX_EXT;
	VkSamplerCreateInfo samplerInfo = {};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.pNext = m_context.bSamplerMinMax ? &reductionInfo : NULL;	// 使えなければオクルージョンカリングはしない
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
	samplerInfo.minLod = 0.0f;
	samplerInfo.maxLod = 16.0f;
	if (vkCreateSampler(m_context.device, &samplerInfo, NULL, &m_reduceSampler) != VK_SUCCESS)
	{
		return false;
	}

	return true;
}

bool CMDKScene::CreateComputePipeline(int nResID, VkPipelineLayout layout, VkPipeline* pPipeline)
{
	VkShaderModule shader = CreateShaderModule(nResID);
	if (shader == VK_NULL_HANDLE)
	{
		return false;
	}

	VkComputePipelineCreateInfo pipelineInfo = {};
	pipelineInfo.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
	pipelineInfo.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
	pipelineInfo.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
	pipelineInfo.stage.module = shader;
	pipelineInfo.stage.pName = "main";
	pipelineInfo.layout = layout;
	bool bResult = vkCreateComputePipelines(m_context.device, VK_NULL_HANDLE, 1, &pipelineInfo, NULL, pPipeline) == VK_SUCCESS;

	vkDestroyShaderModule(m_context.device, shader, NULL);
	return bResult;
}

// v 以下で最大の 2 のべき乗
static uint32_t PreviousPow2(uint32_t v)
{
	uint32_t r = 1;
	while (r * 2 <= v)
	{
		r *= 2;
	}
	return r;
}

bool CMDKScene::SetDepthTarget(VkImage depthImage, const VkImageView depthViews[MAX_VIEWS], VkExtent2D extent)
{
	ReleaseDepthTarget();
	m_depthImage = depthImage;
	for (uint32_t i = 0; i < MAX_VIEWS; i++)
	{
		m_depthViews[i] = (i < m_context.nViewCount) ? depthViews[i] : VK_NULL_HANDLE;
	}
	return CreateDepthPyramid(extent);
}

void CMDKScene::ReleaseDepthTarget()
{
	DestroyDepthPyramid();
	m_depthImage = VK_NULL_HANDLE;
	for (uint32_t i = 0; i < MAX_VIEWS; i++)
	{
		m_depthViews[i] = VK_NULL_HANDLE;
	}
}

// 深度ピラミッド (各ミップの 1 テクセルが、その範囲で一番奥の深度を持つ) と、それを使うデスクリプタセットを作る。
// ビューごとに作る (nViewCount レイヤーの配列画像)。
// 大きさは画面以下の 2 のべき乗にして、どのミップも前のミップのちょうど半分になるようにする
bool CMDKScene::CreateDepthPyramid(VkExtent2D extent)
{
	VkDevice device = m_context.device;
	const uint32_t nViews = m_context.nViewCount;
	m_nPyramidWidth = PreviousPow2(extent.width);
	m_nPyramidHeight = PreviousPow2(extent.height);
	m_nPyramidLevels = 1;
	while ((std::max)(m_nPyramidWidth, m_nPyramidHeight) >> m_nPyramidLevels)
	{
		m_nPyramidLevels++;
	}

	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = VK_FORMAT_R32_SFLOAT;
	imageInfo.extent = { m_nPyramidWidth, m_nPyramidHeight, 1 };
	imageInfo.mipLevels = m_nPyramidLevels;
	imageInfo.arrayLayers = nViews;
	imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
	imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
	imageInfo.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT;
	imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
	imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	if (vkCreateImage(device, &imageInfo, NULL, &m_pyramidImage) != VK_SUCCESS)
	{
		return false;
	}
	VkMemoryRequirements memReq;
	vkGetImageMemoryRequirements(device, m_pyramidImage, &memReq);
	VkMemoryAllocateInfo allocInfo = {};
	allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
	allocInfo.allocationSize = memReq.size;
	allocInfo.memoryTypeIndex = FindMemoryType(memReq.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
	if (vkAllocateMemory(device, &allocInfo, NULL, &m_pyramidMemory) != VK_SUCCESS
		|| vkBindImageMemory(device, m_pyramidImage, m_pyramidMemory, 0) != VK_SUCCESS)
	{
		return false;
	}

	VkImageViewCreateInfo viewInfo = {};
	viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
	viewInfo.image = m_pyramidImage;
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
	viewInfo.format = VK_FORMAT_R32_SFLOAT;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, m_nPyramidLevels, 0, nViews };
	if (vkCreateImageView(device, &viewInfo, NULL, &m_pyramidView) != VK_SUCCESS)
	{
		return false;
	}
	const uint32_t nMipViews = m_nPyramidLevels * nViews;
	m_pyramidMipViews.resize(nMipViews, VK_NULL_HANDLE);
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	for (uint32_t i = 0; i < nMipViews; i++)
	{
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, i / nViews, 1, i % nViews, 1 };
		if (vkCreateImageView(device, &viewInfo, NULL, &m_pyramidMipViews[i]) != VK_SUCCESS)
		{
			return false;
		}
	}

	// ずっと GENERAL のまま読み書きする
	VkCommandBuffer commandBuffer = BeginOneTimeCommands();
	VkImageMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
	barrier.srcAccessMask = 0;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
	barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
	barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
	barrier.image = m_pyramidImage;
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, m_nPyramidLevels, 0, nViews };
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	EndOneTimeCommands(commandBuffer);

	// デスクリプタセット : ミップとビューごとの作成用 (nMipViews 個) と、パスごとのカリング用 (2 個)
	VkDescriptorPoolSize poolSizes[4] = {
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, nMipViews + MDK_PASS_COUNT },
		{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, nMipViews },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 6 * MDK_PASS_COUNT },
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MDK_PASS_COUNT },
	};
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = nMipViews + MDK_PASS_COUNT;
	poolInfo.poolSizeCount = 4;
	poolInfo.pPoolSizes = poolSizes;
	if (vkCreateDescriptorPool(device, &poolInfo, NULL, &m_pyramidPool) != VK_SUCCESS)
	{
		return false;
	}

	m_reduceSets.resize(nMipViews, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < nMipViews; i++)
	{
		VkDescriptorSetAllocateInfo setInfo = {};
		setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		setInfo.descriptorPool = m_pyramidPool;
		setInfo.descriptorSetCount = 1;
		setInfo.pSetLayouts = &m_reduceSetLayout;
		if (vkAllocateDescriptorSets(device, &setInfo, &m_reduceSets[i]) != VK_SUCCESS)
		{
			return false;
		}

		// 0 番のミップはその目の深度バッファ (early パスの後の DEPTH_STENCIL_READ_ONLY_OPTIMAL) から、
		// それ以外は同じ目の 1 つ前のミップから作る
		VkDescriptorImageInfo srcInfo = (i < nViews)
			? VkDescriptorImageInfo{ m_reduceSampler, m_depthViews[i], VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL }
			: VkDescriptorImageInfo{ m_reduceSampler, m_pyramidMipViews[i - nViews], VK_IMAGE_LAYOUT_GENERAL };
		VkDescriptorImageInfo dstInfo = { VK_NULL_HANDLE, m_pyramidMipViews[i], VK_IMAGE_LAYOUT_GENERAL };
		VkWriteDescriptorSet writes[2] = {};
		writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[0].dstSet = m_reduceSets[i];
		writes[0].dstBinding = 0;
		writes[0].descriptorCount = 1;
		writes[0].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
		writes[0].pImageInfo = &srcInfo;
		writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
		writes[1].dstSet = m_reduceSets[i];
		writes[1].dstBinding = 1;
		writes[1].descriptorCount = 1;
		writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
		writes[1].pImageInfo = &dstInfo;
		vkUpdateDescriptorSets(device, 2, writes, 0, NULL);
	}

	for (int nPass = 0; nPass < MDK_PASS_COUNT; nPass++)
	{
		VkDescriptorSetAllocateInfo setInfo = {};
		setInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
		setInfo.descriptorPool = m_pyramidPool;
		setInfo.descriptorSetCount = 1;
		setInfo.pSetLayouts = &m_cullSetLayout;
		if (vkAllocateDescriptorSets(device, &setInfo, &m_cullSets[nPass]) != VK_SUCCESS)
		{
			m_cullSets[nPass] = VK_NULL_HANDLE;
			return false;
		}

		VkDescriptorBufferInfo bufferInfos[8] = {
			{ m_objectBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ m_indirectBuffers[nPass].buffer, 0, VK_WHOLE_SIZE },
			{ m_visibilityBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ m_statsBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ VK_NULL_HANDLE, 0, 0 },	// 4 は深度ピラミッド
			{ m_instanceBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ m_cullUniformBuffer.buffer, 0, sizeof(CullUniforms) },
			{ m_hiddenBuffer.buffer, 0, VK_WHOLE_SIZE },
		};
		VkDescriptorImageInfo pyramidInfo = { m_reduceSampler, m_pyramidView, VK_IMAGE_LAYOUT_GENERAL };
		VkWriteDescriptorSet writes[8] = {};
		for (uint32_t i = 0; i < 8; i++)
		{
			writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[i].dstSet = m_cullSets[nPass];
			writes[i].dstBinding = i;
			writes[i].descriptorCount = 1;
			if (i != 4)
			{
				writes[i].descriptorType = (i == 6) ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				writes[i].pBufferInfo = &bufferInfos[i];
			}
			else
			{
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[i].pImageInfo = &pyramidInfo;
			}
		}
		vkUpdateDescriptorSets(device, 8, writes, 0, NULL);
	}

	return true;
}

void CMDKScene::DestroyDepthPyramid()
{
	VkDevice device = m_context.device;
	if (device == VK_NULL_HANDLE)
	{
		return;
	}
	vkDestroyDescriptorPool(device, m_pyramidPool, NULL);	// デスクリプタセットも一緒に破棄される
	m_pyramidPool = VK_NULL_HANDLE;
	m_reduceSets.clear();
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		m_cullSets[i] = VK_NULL_HANDLE;
	}
	for (VkImageView view : m_pyramidMipViews)
	{
		vkDestroyImageView(device, view, NULL);
	}
	m_pyramidMipViews.clear();
	vkDestroyImageView(device, m_pyramidView, NULL);
	vkDestroyImage(device, m_pyramidImage, NULL);
	vkFreeMemory(device, m_pyramidMemory, NULL);
	m_pyramidView = VK_NULL_HANDLE;
	m_pyramidImage = VK_NULL_HANDLE;
	m_pyramidMemory = VK_NULL_HANDLE;
	m_nPyramidWidth = 0;
	m_nPyramidHeight = 0;
	m_nPyramidLevels = 0;
}

// フレームの最初 : 統計を 0 にし、間接描画コマンドを instanceCount = 0 に戻し、
// 前のフレームの読み書きが終わってから今のフレームの compute が始まるようにする
void CMDKScene::BeginFrame(VkCommandBuffer commandBuffer)
{
	// 前のフレームの compute の書き込みと間接描画コマンドの読み込みが終わってから書き換える
	VkMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
	// (アニメーションで物体データを書き換えるので、前のフレームの頂点シェーダーの読み込みも終わってから)
	vkCmdPipelineBarrier(commandBuffer,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 1, &barrier, 0, NULL, 0, NULL);

	vkCmdFillBuffer(commandBuffer, m_statsBuffer.buffer, 0, VK_WHOLE_SIZE, 0);

	// ノード単位の表示が変わったら、非表示の物体のビットを書く。フェンスを待った後なので、GPU はこのバッファを使っていない
	// (マップしたメモリへの書き込みは、vkQueueSubmit で GPU から見えるようになる)
	if (m_bHiddenChanged && m_pHiddenBuffer != NULL)
	{
		UpdateHiddenBits();
		memcpy(m_pHiddenBuffer, m_hiddenBits.data(), m_hiddenBits.size() * sizeof(uint32_t));
		m_bHiddenChanged = false;
	}

	// アニメーションで変わった物体データ。フェンスを待った後なので、GPU は送るためのバッファを使っていない
	if (m_bAnimationChanged && m_pAnimationStaging != NULL)
	{
		memcpy(m_pAnimationStaging, m_animatedTransforms.data(), m_animatedTransforms.size() * sizeof(MDKObjectTransform));
		std::vector<VkBufferCopy> regions(m_animatedObjects.size());
		for (size_t i = 0; i < m_animatedObjects.size(); i++)
		{
			regions[i].srcOffset = (VkDeviceSize)i * sizeof(MDKObjectTransform);
			regions[i].dstOffset = (VkDeviceSize)m_animatedObjects[i].nObject * sizeof(GPUObject);
			regions[i].size = sizeof(MDKObjectTransform);
		}
		vkCmdCopyBuffer(commandBuffer, m_animationStaging.buffer, m_objectBuffer.buffer, (uint32_t)regions.size(), regions.data());
		m_bAnimationChanged = false;
	}
	for (uint32_t nPass = 0; nPass < MDK_PASS_COUNT && m_nDrawCount > 0; nPass++)
	{
		VkBufferCopy region = { (VkDeviceSize)nPass * m_nDrawCount * sizeof(VkDrawIndexedIndirectCommand), 0,
			(VkDeviceSize)m_nDrawCount * sizeof(VkDrawIndexedIndirectCommand) };
		vkCmdCopyBuffer(commandBuffer, m_drawTemplateBuffer.buffer, m_indirectBuffers[nPass].buffer, 1, &region);
	}

	// 前のフレーム : 見えていたかの書き込み (compute)、深度ピラミッドの読み書き (compute)、
	//               間接描画コマンドの読み込み、インスタンスの物体番号の読み込み (頂点シェーダー)
	// 今のフレーム : 統計の 0 クリアと間接描画コマンドのコピー、アニメーションの物体データのコピー (transfer)。
	// 物体データはカリング (compute) と頂点シェーダーが読む。
	// スキンの頂点を skin.comp (compute) が書くので、前のフレームの頂点バッファの読み込み (vertex input) も終わってから
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(commandBuffer,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT
			| VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);

	Skin(commandBuffer);
}

int CMDKScene::GetAnimationCount() const
{
	return m_nAnimationCount;
}

// モデルごとに CMDKglTF でノードの行列を計算し直し、動く物体の M と境界球 (と半透明の物体の並べ替えの位置) を更新する。
// GPU が使っているデータには触らないので、いつ呼んでもよい (GPU には次の BeginFrame で送る)
bool CMDKScene::UpdateAnimation(int nAnimation, double dTime)
{
	if (nAnimation < 0 || nAnimation >= m_nAnimationCount)
	{
		return false;
	}
	CMDKglTF* pglTF = CMDKglTF::GetInstance();

	// nAnimation 番のアニメーションがあるモデルを、それぞれのアニメーションの時刻の姿勢にする
	std::vector<bool> applied(m_models.size(), false);
	bool bApplied = false;
	for (int nModel = 0; nModel < (int)m_models.size(); nModel++)
	{
		MDKModel& model = m_models[nModel];
		MDKglTFAnimation animation;
		if (nAnimation >= model.nAnimationCount || !pglTF->SelectModel(model.nglTFModel) || !pglTF->GetAnimation(nAnimation, &animation))
		{
			continue;
		}

		// 最初のキーフレームから最後のキーフレームまでを繰り返す
		double dDuration = (double)animation.endTime - (double)animation.startTime;
		float fTime = animation.startTime;
		if (dDuration > 0.0 && dTime > 0.0)
		{
			fTime = (float)(animation.startTime + fmod(dTime, dDuration));
		}
		if (!pglTF->ApplyAnimation(nAnimation, fTime))
		{
			continue;
		}

		// スキン : joint 行列と、スキン付きの形状の境界球。頂点は次の BeginFrame で skin.comp が動かす
		if (!model.skinJointFirst.empty())
		{
			UpdateSkinMatrices(nModel);
			for (MDKSkinShape& shape : m_skinShapes)
			{
				if (shape.nModel == nModel)
				{
					UpdateSkinBounds(shape);
					m_bSkinChanged = true;
				}
			}
		}
		applied[nModel] = true;
		bApplied = true;
	}
	if (!bApplied)
	{
		return false;
	}

	int nSelected = -1;		// CMDKglTF で選んでいるモデル (選び直す回数を減らす)
	for (size_t i = 0; i < m_animatedObjects.size(); i++)
	{
		const MDKAnimatedObject& object = m_animatedObjects[i];
		if (!applied[object.nModel])
		{
			continue;
		}
		if (object.nSkinShape >= 0)
		{
			// スキン付きの物体の M はシーンの配置のまま
			m_animatedTransforms[i].M = m_World;
			m_animatedTransforms[i].Sphere = m_skinShapes[object.nSkinShape].Sphere;
			continue;
		}
		if (nSelected != object.nModel)
		{
			pglTF->SelectModel(m_models[object.nModel].nglTFModel);
			nSelected = object.nModel;
		}
		MDKglTFNode node;
		if (!pglTF->GetNode(object.nNode, &node))
		{
			continue;
		}
		MDKObjectTransform& transform = m_animatedTransforms[i];
		transform.M = m_World * glm::make_mat4(node.worldMatrix);	// LoadglTFModel と同じく、シーンの配置を掛ける
		glm::vec3 wMin, wMax;
		transform.Sphere = ComputeSphere(object.vLocalMin, object.vLocalMax, transform.M, &wMin, &wMax);
	}
	// 動く半透明の物体の、並べ替えの位置と表裏
	if (!m_transparentAnimated.empty())
	{
		for (MDKTransparentDraw& draw : m_transparentDraws)
		{
			int nAnimated = m_transparentAnimated[draw.nDraw];
			if (nAnimated >= 0)
			{
				const glm::mat4& M = m_animatedTransforms[nAnimated].M;
				draw.center = glm::vec3(m_animatedTransforms[nAnimated].Sphere);
				draw.bMirrored = glm::determinant(glm::mat3(M)) < 0.0f;
			}
		}
	}
	m_bAnimationChanged = true;
	return true;
}

// 物体ごとに描くかどうかを compute シェーダーで決め、間接描画コマンドの instanceCount とインスタンスの物体番号を書く
void CMDKScene::Cull(VkCommandBuffer commandBuffer, MDKRenderPass pass)
{
	if (m_cullSets[pass] == VK_NULL_HANDLE)
	{
		return;
	}

	// 視錐台、LOD の視点、目ごとのビュー・射影は SetViewProjection で CullUniforms に書いてある
	CullParams params = {};
	params.pyramidWidth = (float)m_nPyramidWidth;
	params.pyramidHeight = (float)m_nPyramidHeight;
	params.objectCount = m_nObjectCount;
	params.pass = (uint32_t)pass;
	params.modelMask = 0;
	for (int nType = 0; nType < (int)m_models.size(); nType++)
	{
		if (m_models[nType].bLoaded && m_models[nType].bVisible)
		{
			params.modelMask |= 1u << nType;
		}
	}
	params.occlusionEnabled = m_bOcclusion ? 1 : 0;
	params.frustumEnabled = m_bFrustum ? 1 : 0;
	params.lodEnabled = m_bLod ? 1 : 0;

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_cullPipeline);
	vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_cullPipelineLayout, 0, 1, &m_cullSets[pass], 0, NULL);
	vkCmdPushConstants(commandBuffer, m_cullPipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), &params);
	vkCmdDispatch(commandBuffer, (m_nObjectCount + CULL_GROUP_SIZE - 1) / CULL_GROUP_SIZE, 1, 1);

	// 書いた間接描画コマンドとインスタンスの物体番号を、この後の描画で読む
	VkMemoryBarrier barrier = {};
	barrier.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_SHADER_READ_BIT;
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
		0, 1, &barrier, 0, NULL, 0, NULL);
}

// early パスの深度バッファから、ビューごとの深度ピラミッドを作る (レンダーパスの外で呼ぶ)
void CMDKScene::BuildDepthPyramid(VkCommandBuffer commandBuffer)
{
	if (!m_bOcclusion || m_pyramidImage == VK_NULL_HANDLE)
	{
		return;
	}

	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_reducePipeline);
	for (uint32_t i = 0; i < m_nPyramidLevels; i++)
	{
		uint32_t nWidth = (std::max)(1u, m_nPyramidWidth >> i);
		uint32_t nHeight = (std::max)(1u, m_nPyramidHeight >> i);
		glm::vec2 size((float)nWidth, (float)nHeight);

		vkCmdPushConstants(commandBuffer, m_reducePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), &size);
		for (uint32_t nView = 0; nView < m_context.nViewCount; nView++)
		{
			vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_reducePipelineLayout, 0, 1, &m_reduceSets[i * m_context.nViewCount + nView], 0, NULL);
			vkCmdDispatch(commandBuffer, (nWidth + REDUCE_GROUP_SIZE - 1) / REDUCE_GROUP_SIZE, (nHeight + REDUCE_GROUP_SIZE - 1) / REDUCE_GROUP_SIZE, 1);
		}

		// このミップを、次のミップの作成と late パスのカリングで読む
		VkImageMemoryBarrier barrier = {};
		barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
		barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
		barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
		barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
		barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
		barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
		barrier.image = m_pyramidImage;
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, m_context.nViewCount };
		vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	}
}

// pass の間接描画コマンドで描く (レンダーパスの中で呼ぶ)。不透明の物体はテクスチャごとに 1 回の vkCmdDrawIndexedIndirect
void CMDKScene::Draw(VkCommandBuffer commandBuffer, VkExtent2D extent, MDKRenderPass pass)
{
	// Use our shader (どのモデルも同じシェーダーで描く)
	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

	VkViewport viewport = { 0.0f, 0.0f, (float)extent.width, (float)extent.height, 0.0f, 1.0f };
	vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
	VkRect2D scissor = { { 0, 0 }, extent };
	vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

	VkDeviceSize offset = 0;
	vkCmdBindVertexBuffers(commandBuffer, 0, 1, &m_vertexBuffer.buffer, &offset);
	vkCmdBindIndexBuffer(commandBuffer, m_indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);

	VkBuffer indirectBuffer = m_indirectBuffers[pass].buffer;
	for (const MDKBatch& batch : m_batches)
	{
		// SceneUniforms, myTextureSampler, Objects, Instances and Lights
		vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_textures[batch.nTexture].descriptorSet, 0, NULL);
		DrawIndirect(commandBuffer, indirectBuffer, batch.nFirstDraw, batch.nDrawCount);
	}

	// 半透明の物体は、不透明の物体がすべて描き終わってから描く
	if (pass == MDK_PASS_LATE)
	{
		DrawTransparent(commandBuffer, indirectBuffer);
	}
}

// nFirstDraw から nDrawCount 個の間接描画コマンドで描く
void CMDKScene::DrawIndirect(VkCommandBuffer commandBuffer, VkBuffer indirectBuffer, uint32_t nFirstDraw, uint32_t nDrawCount)
{
	const uint32_t nStride = sizeof(VkDrawIndexedIndirectCommand);
	VkDeviceSize nOffset = (VkDeviceSize)nFirstDraw * nStride;
	// 1 回で描ける数 (maxDrawIndirectCount) を超える場合は分けて呼ぶ。multiDrawIndirect が使えなければ 1 つずつ呼ぶ
	const uint32_t nMaxCount = m_context.bMultiDrawIndirect ? m_context.nMaxDrawIndirectCount : 1;
	while (nDrawCount > 0)
	{
		uint32_t nCount = (std::min)(nDrawCount, nMaxCount);
		vkCmdDrawIndexedIndirect(commandBuffer, indirectBuffer, nOffset, nCount, nStride);
		nOffset += (VkDeviceSize)nCount * nStride;
		nDrawCount -= nCount;
	}
}

// 半透明の物体を、視点 (両目の中点) から遠い順に描く。物体ごとに、裏面、表面の順に描く。
// 並べ替えは物体単位なので、入り組んだ形や食い込んだ物体では順番が正しくないことがある。
// カリングで描かないことにした物体も、instanceCount が 0 のコマンドとして呼ぶ
void CMDKScene::DrawTransparent(VkCommandBuffer commandBuffer, VkBuffer indirectBuffer)
{
	if (m_transparentDraws.empty())
	{
		return;
	}

	glm::vec3 eye(0.0f);
	for (uint32_t i = 0; i < m_context.nViewCount; i++)
	{
		eye += glm::vec3(glm::inverse(m_Views[i])[3]) / (float)m_context.nViewCount;
	}
	std::stable_sort(m_transparentDraws.begin(), m_transparentDraws.end(), [&eye](const MDKTransparentDraw& a, const MDKTransparentDraw& b)
		{
			glm::vec3 da = a.center - eye;
			glm::vec3 db = b.center - eye;
			return glm::dot(da, da) > glm::dot(db, db);
		});

	uint32_t nTexture = UINT32_MAX;
	for (const MDKTransparentDraw& draw : m_transparentDraws)
	{
		if (draw.nTexture != nTexture)
		{
			nTexture = draw.nTexture;
			vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_textures[nTexture].descriptorSet, 0, NULL);
		}
		for (int i = 0; i < 2; i++)
		{
			vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_transparentPipelines[draw.bMirrored ? 1 - i : i]);
			DrawIndirect(commandBuffer, indirectBuffer, draw.nDraw, 1);
		}
	}
}

void CMDKScene::Term()
{
	VkDevice device = m_context.device;
	if (device == VK_NULL_HANDLE)
	{
		return;
	}

	DestroyDepthPyramid();
	vkDestroyPipeline(device, m_cullPipeline, NULL);
	vkDestroyPipelineLayout(device, m_cullPipelineLayout, NULL);
	vkDestroyDescriptorSetLayout(device, m_cullSetLayout, NULL);
	vkDestroyPipeline(device, m_reducePipeline, NULL);
	vkDestroyPipelineLayout(device, m_reducePipelineLayout, NULL);
	vkDestroyDescriptorSetLayout(device, m_reduceSetLayout, NULL);
	vkDestroySampler(device, m_reduceSampler, NULL);
	m_cullPipeline = VK_NULL_HANDLE;
	m_cullPipelineLayout = VK_NULL_HANDLE;
	m_cullSetLayout = VK_NULL_HANDLE;
	m_reducePipeline = VK_NULL_HANDLE;
	m_reducePipelineLayout = VK_NULL_HANDLE;
	m_reduceSetLayout = VK_NULL_HANDLE;
	m_reduceSampler = VK_NULL_HANDLE;

	if (m_pStats != NULL)
	{
		vkUnmapMemory(device, m_statsBuffer.memory);
		m_pStats = NULL;
	}
	DestroyBuffer(&m_vertexBuffer);
	DestroyBuffer(&m_indexBuffer);
	DestroyBuffer(&m_objectBuffer);
	DestroyBuffer(&m_lightBuffer);
	DestroyBuffer(&m_drawTemplateBuffer);
	DestroyBuffer(&m_instanceBuffer);
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		DestroyBuffer(&m_indirectBuffers[i]);
	}
	DestroyBuffer(&m_visibilityBuffer);
	DestroyBuffer(&m_statsBuffer);
	if (m_pHiddenBuffer != NULL)
	{
		vkUnmapMemory(device, m_hiddenBuffer.memory);
		m_pHiddenBuffer = NULL;
	}
	DestroyBuffer(&m_hiddenBuffer);
	m_objectNodes.clear();
	m_hiddenBits.clear();
	m_bHiddenChanged = false;
	if (m_pAnimationStaging != NULL)
	{
		vkUnmapMemory(device, m_animationStaging.memory);
		m_pAnimationStaging = NULL;
	}
	DestroyBuffer(&m_animationStaging);
	m_animatedObjects.clear();
	m_animatedTransforms.clear();
	m_transparentAnimated.clear();
	m_nAnimationCount = 0;
	m_bAnimationChanged = false;
	if (m_pJointBuffer != NULL)
	{
		vkUnmapMemory(device, m_jointBuffer.memory);
		m_pJointBuffer = NULL;
	}
	DestroyBuffer(&m_jointBuffer);
	DestroyBuffer(&m_skinSourceBuffer);
	vkDestroyPipeline(device, m_skinPipeline, NULL);
	vkDestroyPipelineLayout(device, m_skinPipelineLayout, NULL);
	vkDestroyDescriptorSetLayout(device, m_skinSetLayout, NULL);
	vkDestroyDescriptorPool(device, m_skinPool, NULL);	// デスクリプタセットも一緒に破棄される
	m_skinPipeline = VK_NULL_HANDLE;
	m_skinPipelineLayout = VK_NULL_HANDLE;
	m_skinSetLayout = VK_NULL_HANDLE;
	m_skinPool = VK_NULL_HANDLE;
	m_skinSet = VK_NULL_HANDLE;
	m_skinShapes.clear();
	m_jointMatrices.clear();
	m_jointWorlds.clear();
	m_skinSource.clear();
	m_nSkinDestVertex = 0;
	m_nSkinDestCount = 0;
	m_bSkinChanged = false;
	m_batches.clear();
	m_transparentDraws.clear();
	m_nObjectCount = 0;
	m_nDrawCount = 0;
	m_nHostBufferBytes = 0;
	m_models.clear();
	CMDKglTF::GetInstance()->Clear();

	for (MDKTexture& texture : m_textures)
	{
		vkDestroyImageView(device, texture.view, NULL);
		vkDestroyImage(device, texture.image, NULL);
		vkFreeMemory(device, texture.memory, NULL);
	}
	m_textures.clear();	// デスクリプタセットはプールと一緒に破棄される

	vkDestroyPipeline(device, m_pipeline, NULL);
	for (VkPipeline& pipeline : m_transparentPipelines)
	{
		vkDestroyPipeline(device, pipeline, NULL);
		pipeline = VK_NULL_HANDLE;
	}
	vkDestroyPipelineLayout(device, m_pipelineLayout, NULL);
	vkDestroyDescriptorPool(device, m_descriptorPool, NULL);
	vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, NULL);
	vkDestroySampler(device, m_sampler, NULL);
	vkDestroyBuffer(device, m_uniformBuffer, NULL);
	vkFreeMemory(device, m_uniformMemory, NULL);
	DestroyBuffer(&m_cullUniformBuffer);

	m_pipeline = VK_NULL_HANDLE;
	m_pipelineLayout = VK_NULL_HANDLE;
	m_descriptorPool = VK_NULL_HANDLE;
	m_descriptorSetLayout = VK_NULL_HANDLE;
	m_sampler = VK_NULL_HANDLE;
	m_uniformBuffer = VK_NULL_HANDLE;
	m_uniformMemory = VK_NULL_HANDLE;
}

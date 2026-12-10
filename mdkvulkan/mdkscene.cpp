#include "framework.h"
#include "mdkgltf.h"
#include "mdkscene.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <vector>
#include <string>
#include <sstream>
#include <cfloat>
#include <algorithm>
#include <tuple>

#include "resource.h"

extern HINSTANCE g_hInst;	// mdkvulkan.dll (シェーダーと立方体はこの DLL のリソース)

#pragma pack(push, 1)
struct TargaHeader
{
	unsigned char idLength;
	unsigned char colorMapType;
	unsigned char imageType;
	unsigned short colorMapOrigin;
	unsigned short colorMapLength;
	unsigned char colorMapDepth;
	unsigned short xOrigin;
	unsigned short yOrigin;
	unsigned short width;
	unsigned short height;
	unsigned char bpp;
	unsigned char descriptor;
};
#pragma pack(pop)

// シェーダーの SceneUniforms ブロック (std140) と同じ並び。フレームごとに 1 回書き換える
struct SceneUniforms
{
	glm::mat4 P;
	glm::mat4 V;
	glm::vec4 LightPosition_worldspace;
};

// シェーダーの ObjectData (std430) と同じ並び。物体 (描画単位) ごとに 1 つ
struct GPUObject
{
	glm::mat4 M;
	glm::vec4 BaseColor;
	glm::vec4 Sphere;			// ワールド座標での境界球
	glm::uvec4 Draw;			// 間接描画コマンドの番号, そのコマンドのインスタンスの開始位置, モデルの種類, indexCount
	glm::vec4 LodSphere;		// MSFT_lod : LOD グループ全体の境界球
	glm::vec4 Lod;				// MSFT_lod : 画面占有率の下限, 上限 (負なら上限なし), LOD レベル, 0
};

// cull.comp の push constant と同じ並び
struct CullParams
{
	glm::mat4 View;
	float P00;
	float P11;
	float znear;
	float zfar;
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

static const glm::vec4 LIGHT_POSITION(4, 4, -4, 1);
static const uint32_t CULL_GROUP_SIZE = 64;			// cull.comp の local_size_x
static const uint32_t REDUCE_GROUP_SIZE = 16;		// depthreduce.comp の local_size_x, y

CMDKScene::CMDKScene()
	: m_context()
	, m_descriptorSetLayout(VK_NULL_HANDLE)
	, m_descriptorPool(VK_NULL_HANDLE)
	, m_pipelineLayout(VK_NULL_HANDLE)
	, m_pipeline(VK_NULL_HANDLE)
	, m_uniformBuffer(VK_NULL_HANDLE)
	, m_uniformMemory(VK_NULL_HANDLE)
	, m_sampler(VK_NULL_HANDLE)
	, m_bglTFLoaded(false)
	, m_View(1.0f)
	, m_Projection(1.0f)
	, m_vertexBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_indexBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_objectBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_drawTemplateBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_instanceBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_visibilityBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_statsBuffer({ VK_NULL_HANDLE, VK_NULL_HANDLE })
	, m_pStats(NULL)
	, m_nObjectCount(0)
	, m_nDrawCount(0)
	, m_bOcclusion(true)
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
	, m_depthView(VK_NULL_HANDLE)
	, m_pyramidImage(VK_NULL_HANDLE)
	, m_pyramidMemory(VK_NULL_HANDLE)
	, m_pyramidView(VK_NULL_HANDLE)
	, m_nPyramidWidth(0)
	, m_nPyramidHeight(0)
	, m_nPyramidLevels(0)
{
	for (MDKModel& model : m_models)
	{
		model.bLoaded = false;
		model.bVisible = true;
	}
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		m_indirectBuffers[i] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
		m_cullSets[i] = VK_NULL_HANDLE;
	}
}

CMDKScene::~CMDKScene()
{
}

// Init の前に呼ぶ。ファイルを読むだけで、GPU のデータは Init で作る
bool CMDKScene::LoadglTF(const TCHAR* pszName)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();
	m_bglTFLoaded = (pglTF != NULL) && pglTF->LoadglTF(pszName);
	return m_bglTFLoaded;
}

bool CMDKScene::Init(const MDKVulkanContext& context, int nWidth, int nHeight)
{
	m_context = context;
	m_bOcclusion = m_context.bSamplerMinMax;

	// Projection matrix : Vulkan は深度が 0..1 で、Y 軸が下向き
	glm::mat4 Projection = glm::perspectiveRH_ZO(glm::radians(45.0f), (float)nWidth / (float)nHeight, 0.1f, 100.0f);
	Projection[1][1] *= -1.0f;

	// Camera matrix
	glm::mat4 View = glm::lookAt(
		glm::vec3(4, 3, -3), // Camera is at (4,3,-3), in World Space
		glm::vec3(0, 0, 0), // and looks at the origin
		glm::vec3(0, 1, 0)  // Head is up (set to 0,-1,0 to look upside-down)
	);
	m_View = View;
	m_Projection = Projection;

	// 初期値を書き込んでおく (ビューが変わったら SetViewProjection で書き換える)
	SceneUniforms uniforms;
	uniforms.P = Projection;
	uniforms.V = View;
	uniforms.LightPosition_worldspace = LIGHT_POSITION;
	if (!CreateBuffer(sizeof(uniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, &uniforms, &m_uniformBuffer, &m_uniformMemory))
	{
		return false;
	}

	if (!CreateDescriptorPool())
	{
		return false;
	}

	// LoadObjFromBuffer は V 座標を反転するので、繰り返しで 0..1 に折り返す
	VkSamplerCreateInfo samplerInfo = {};
	samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
	samplerInfo.magFilter = VK_FILTER_LINEAR;
	samplerInfo.minFilter = VK_FILTER_LINEAR;
	samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
	samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
	samplerInfo.maxLod = 0.0f;
	if (vkCreateSampler(m_context.device, &samplerInfo, NULL, &m_sampler) != VK_SUCCESS)
	{
		return false;
	}

	// 0 番のテクスチャ : テクスチャのないマテリアルは白を使い、BaseColor だけで色を決める
	static const unsigned char white[4] = { 255, 255, 255, 255 };
	uint32_t nWhite = 0;
	if (!CreateTexture(white, 1, 1, &nWhite))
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

	if (!LoadResourceModel(IDR_CUBE_OBJ, IDR_CUBE_TGA, &m_models[MDK_MODEL_RESOURCE]))
	{
		return false;
	}

	// glTF は読めなくても、リソースのモデルだけで続ける
	if (m_bglTFLoaded && !LoadglTFModel(&m_models[MDK_MODEL_GLTF]))
	{
		m_models[MDK_MODEL_GLTF].items.clear();
		m_models[MDK_MODEL_GLTF].bLoaded = false;
	}

	// 全モデルの頂点・インデックス・物体データを GPU に置く
	return BuildGPUScene();
}

// GPU がユニフォームバッファを使っていないとき (フェンスを待った後) に呼ぶこと
void CMDKScene::SetViewProjection(const glm::mat4& View, const glm::mat4& Projection)
{
	m_View = View;
	m_Projection = Projection;

	if (m_uniformMemory == VK_NULL_HANDLE)
	{
		return;
	}

	SceneUniforms uniforms;
	uniforms.P = Projection;
	uniforms.V = View;
	uniforms.LightPosition_worldspace = LIGHT_POSITION;

	void* pMapped = NULL;
	if (vkMapMemory(m_context.device, m_uniformMemory, 0, sizeof(uniforms), 0, &pMapped) == VK_SUCCESS)
	{
		memcpy(pMapped, &uniforms, sizeof(uniforms));
		vkUnmapMemory(m_context.device, m_uniformMemory);
	}
}

bool CMDKScene::IsModelLoaded(MDKModelType type) const
{
	return type >= 0 && type < MDK_MODEL_COUNT && m_models[type].bLoaded;
}

bool CMDKScene::IsModelVisible(MDKModelType type) const
{
	return IsModelLoaded(type) && m_models[type].bVisible;
}

// カリングの compute シェーダーに表示中のモデルを渡すだけなので、フレームの間ならいつ呼んでもよい
void CMDKScene::SetModelVisible(MDKModelType type, bool bVisible)
{
	if (type < 0 || type >= MDK_MODEL_COUNT)
	{
		return;
	}
	m_models[type].bVisible = bVisible;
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

// 物体の範囲 (モデル座標の AABB) を Model で変換し、ワールド座標の境界球にする
glm::vec4 CMDKScene::ComputeSphere(const glm::vec3& vMin, const glm::vec3& vMax, const glm::mat4& Model)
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
	glm::vec3 center = (wMin + wMax) * 0.5f;
	return glm::vec4(center, glm::length(wMax - center));
}

bool CMDKScene::LoadTexture(int nResID, uint32_t* pnTexture)
{
	char* pData = NULL;
	unsigned int nSize = 0;
	if (!LoadBinary(g_hInst, nResID, &pData, &nSize))
	{
		return false;
	}

	unsigned char* pImage = NULL;
	unsigned short sWidth = 0;
	unsigned short sHeight = 0;
	unsigned int nImageSize = LoadTGAFromBuffer(pData, nSize, &pImage, &sWidth, &sHeight);
	delete[] pData;
	if (nImageSize == 0)
	{
		return false;
	}

	bool bResult = CreateTexture(pImage, sWidth, sHeight, pnTexture);
	delete[] pImage;
	return bResult;
}

// RGBA の画素からテクスチャを作り、m_textures に追加する
bool CMDKScene::CreateTexture(const unsigned char* pPixels, uint32_t nWidth, uint32_t nHeight, uint32_t* pnTexture)
{
	VkDeviceSize nImageSize = (VkDeviceSize)nWidth * nHeight * 4;
	MDKTexture texture = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };

	// 画素データをステージングバッファに置いて、GPU 側のイメージにコピーする
	VkBuffer stagingBuffer = VK_NULL_HANDLE;
	VkDeviceMemory stagingMemory = VK_NULL_HANDLE;
	if (!CreateBuffer(nImageSize, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
		VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT, pPixels, &stagingBuffer, &stagingMemory))
	{
		vkDestroyBuffer(m_context.device, stagingBuffer, NULL);
		vkFreeMemory(m_context.device, stagingMemory, NULL);
		return false;
	}

	VkImageCreateInfo imageInfo = {};
	imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
	imageInfo.imageType = VK_IMAGE_TYPE_2D;
	imageInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
	imageInfo.extent = { nWidth, nHeight, 1 };
	imageInfo.mipLevels = 1;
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
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };

		barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
		barrier.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
		barrier.srcAccessMask = 0;
		barrier.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
		vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);

		VkBufferImageCopy region = {};
		region.imageSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
		region.imageExtent = { nWidth, nHeight, 1 };
		vkCmdCopyBufferToImage(commandBuffer, stagingBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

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
		viewInfo.format = VK_FORMAT_R8G8B8A8_UNORM;
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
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

void CMDKScene::DestroyBuffer(MDKBuffer* pBuffer)
{
	vkDestroyBuffer(m_context.device, pBuffer->buffer, NULL);
	vkFreeMemory(m_context.device, pBuffer->memory, NULL);
	pBuffer->buffer = VK_NULL_HANDLE;
	pBuffer->memory = VK_NULL_HANDLE;
}

// 頂点 (位置, 法線, UV) とインデックスは、全モデルで共通のバッファに追加する (BuildGPUScene で GPU に置く)
bool CMDKScene::LoadResourceModel(int nObjResID, int nTgaResID, MDKModel* pModel)
{
	uint32_t nTexture = 0;
	if (!LoadTexture(nTgaResID, &nTexture))
	{
		return false;
	}

	char* pszObj = NULL;
	if (!LoadShader(g_hInst, nObjResID, &pszObj))
	{
		return false;
	}

	std::vector<unsigned int> vertexIndices, uvIndices, normalIndices;
	std::vector<Vec3> temp_vertices;
	std::vector<Vec2> temp_uvs;
	std::vector<Vec3> temp_normals;
	Vec3 vMax, vMin;
	int nMode = LoadObjFromBuffer(1.0f, pszObj, vertexIndices, uvIndices, normalIndices, temp_vertices, temp_uvs, temp_normals, &vMax, &vMin);
	delete[] pszObj;
	if (nMode == 0)
	{
		return false;
	}

	std::vector<Vec3> vertices;
	std::vector<Vec2> uvs;
	std::vector<Vec3> normals;
	if (!ExtractObjModel(vertexIndices, uvIndices, normalIndices, temp_vertices, temp_uvs, temp_normals, vertices, uvs, normals))
	{
		return false;
	}
	// 同じ頂点をまとめて、頂点 (位置, 法線, UV) とインデックスに分ける
	std::vector<unsigned short> indices;
	std::vector<float> indexed_vertices;
	if (!ReIndexObjModel(vertices, uvs, normals, indices, indexed_vertices))
	{
		return false;
	}

	MDKDrawItem item;
	item.nVertexOffset = (int32_t)(m_vertexData.size() / 8);
	item.nFirstIndex = (uint32_t)m_indexData.size();
	item.nIndexCount = (uint32_t)indices.size();
	item.nTexture = nTexture;
	item.Model = glm::mat4(1.0f);
	item.BaseColor = glm::vec4(1.0f);
	item.Sphere = ComputeSphere(glm::vec3(vMin.x, vMin.y, vMin.z), glm::vec3(vMax.x, vMax.y, vMax.z), item.Model);
	item.LodSphere = item.Sphere;
	item.Lod = glm::vec4(0.0f, -1.0f, 0.0f, 0.0f);	// LOD グループに入っていない
	pModel->items.push_back(item);

	m_vertexData.insert(m_vertexData.end(), indexed_vertices.begin(), indexed_vertices.end());
	m_indexData.insert(m_indexData.end(), indices.begin(), indices.end());

	pModel->bLoaded = true;
	return true;
}

// LoadglTF で読んだ glTF から、描画単位と頂点・インデックスを作る。
// glTF の頂点データ (GetVertexData) は共通の頂点バッファに 1 回だけ入れ、それを使う primitive は vertexOffset で参照する
bool CMDKScene::LoadglTFModel(MDKModel* pModel)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();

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

	// シーンのルートからノードをたどり、メッシュを持つノードの primitive を描画の単位にする。
	// MSFT_lod のノード (extras に MSFT_screencoverage があるもの) は LOD グループにする。
	// LOD 0 はそのノードと子孫、LOD 1, 2, ... は ids のノードと子孫で、元のノードと入れ替えて描く。
	// LOD のレベルの数は「LOD ノードの数 + 1」と「MSFT_screencoverage の値の数」の小さい方。
	// LOD グループの中にある MSFT_lod は使わない (LOD 0 だけを描く)
	struct StackEntry
	{
		int nNode;
		int nLodGroup;			// LOD グループの番号 (入っていなければ -1)
		int nLodLevel;
	};
	struct LodGroup
	{
		std::vector<float> coverages;	// LOD 0, 1, ... を使い始める画面占有率
	};
	std::vector<LodGroup> lodGroups;
	std::vector<int> itemGroups;			// items と同じ並びで、LOD グループの番号 (-1 は入っていない)
	std::vector<int> itemLevels;
	std::vector<MDKDrawItem> items;
	std::vector<StackEntry> stack;
	for (int i = pglTF->GetRootNodeCount() - 1; i >= 0; i--)
	{
		stack.push_back({ pglTF->GetRootNode(i), -1, 0 });
	}
	std::vector<bool> visited(pglTF->GetNodeCount(), false);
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

		if (entry.nLodGroup < 0 && node.nLodCount > 0 && node.nScreenCoverageCount > 0)
		{
			// 新しい LOD グループ。このノードが LOD 0 で、LOD 1, 2, ... のノードは後でたどる
			LodGroup group;
			unsigned int nLevels = (std::min)(node.nLodCount + 1, node.nScreenCoverageCount);
			group.coverages.assign(node.pScreenCoverages, node.pScreenCoverages + nLevels);
			entry.nLodGroup = (int)lodGroups.size();
			entry.nLodLevel = 0;
			lodGroups.push_back(group);
			for (int nLevel = (int)nLevels - 1; nLevel >= 1; nLevel--)
			{
				stack.push_back({ node.pLods[nLevel - 1], entry.nLodGroup, nLevel });
			}
		}
		for (int c = (int)node.nChildCount - 1; c >= 0; c--)
		{
			stack.push_back({ node.pChildren[c], entry.nLodGroup, entry.nLodLevel });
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
			MDKDrawItem item;
			item.nVertexOffset = vertexOffset[primitive.nVertexData];
			item.nFirstIndex = info.nFirstIndex;
			item.nIndexCount = primitive.nIndexCount;
			item.nTexture = 0;	// glTF のテクスチャはまだ使わない (白)
			item.Model = glm::make_mat4(node.worldMatrix);
			item.BaseColor = glm::vec4(1.0f);
			MDKglTFMaterial material;
			if (primitive.nMaterial >= 0 && pglTF->GetMaterial(primitive.nMaterial, &material))
			{
				item.BaseColor = glm::make_vec4(material.baseColorFactor);
			}
			item.Sphere = ComputeSphere(info.vMin, info.vMax, item.Model);
			item.LodSphere = item.Sphere;
			item.Lod = glm::vec4(0.0f, -1.0f, 0.0f, 0.0f);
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
	for (int nGroup = 0; nGroup < (int)lodGroups.size(); nGroup++)
	{
		bool bHasLevel0 = false;
		for (size_t i = 0; i < items.size(); i++)
		{
			if (itemGroups[i] == nGroup && itemLevels[i] == 0)
			{
				bHasLevel0 = true;
				break;
			}
		}
		auto isBoundItem = [&](size_t i) { return itemGroups[i] == nGroup && (!bHasLevel0 || itemLevels[i] == 0); };
		glm::vec3 vMin(FLT_MAX), vMax(-FLT_MAX);
		for (size_t i = 0; i < items.size(); i++)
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
		for (size_t i = 0; i < items.size(); i++)
		{
			if (isBoundItem(i))
			{
				fRadius = (std::max)(fRadius, glm::length(glm::vec3(items[i].Sphere) - center) + items[i].Sphere.w);
			}
		}
		const std::vector<float>& coverages = lodGroups[nGroup].coverages;
		for (size_t i = 0; i < items.size(); i++)
		{
			if (itemGroups[i] == nGroup)
			{
				int nLevel = itemLevels[i];
				items[i].LodSphere = glm::vec4(center, fRadius);
				items[i].Lod = glm::vec4(coverages[nLevel], (nLevel == 0) ? -1.0f : coverages[nLevel - 1], (float)nLevel, 0.0f);
			}
		}
	}

	// 成功したときだけ共通のバッファに追加する
	m_vertexData.insert(m_vertexData.end(), vertices.begin(), vertices.end());
	m_indexData.insert(m_indexData.end(), indices.begin(), indices.end());
	pModel->items = items;
	pModel->bLoaded = true;
	return true;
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
		std::vector<GPUObject> objects;
	};
	typedef std::tuple<uint32_t, int32_t, uint32_t, uint32_t> GroupKey;
	std::map<GroupKey, uint32_t> groupIndex;
	std::vector<DrawGroup> groups;
	for (int nType = 0; nType < MDK_MODEL_COUNT; nType++)
	{
		const MDKModel& model = m_models[nType];
		if (!model.bLoaded)
		{
			continue;
		}
		for (const MDKDrawItem& item : model.items)
		{
			GroupKey key = std::make_tuple(item.nTexture, item.nVertexOffset, item.nFirstIndex, item.nIndexCount);
			auto it = groupIndex.find(key);
			if (it == groupIndex.end())
			{
				it = groupIndex.insert(std::make_pair(key, (uint32_t)groups.size())).first;
				groups.push_back({ item.nTexture, item.nVertexOffset, item.nFirstIndex, item.nIndexCount });
			}
			GPUObject object;
			object.M = item.Model;
			object.BaseColor = item.BaseColor;
			object.Sphere = item.Sphere;
			object.Draw = glm::uvec4(0, 0, (uint32_t)nType, item.nIndexCount);	// x, y は下で決める
			object.LodSphere = item.LodSphere;
			object.Lod = item.Lod;
			groups[it->second].objects.push_back(object);
		}
	}
	if (groups.empty() || m_vertexData.empty() || m_indexData.empty())
	{
		return false;
	}

	// テクスチャごとに 1 回の間接描画で描けるように、テクスチャの順に並べる (同じテクスチャの中では見つかった順)
	std::stable_sort(groups.begin(), groups.end(), [](const DrawGroup& a, const DrawGroup& b) { return a.nTexture < b.nTexture; });

	// 物体はコマンドの順に並べる。コマンドのインスタンスの物体番号は、インスタンスのバッファの
	// [そのコマンドの最初の物体の位置, + 物体の数) に書く (late パスは物体数だけ後ろ)
	std::vector<GPUObject> objects;
	std::vector<VkDrawIndexedIndirectCommand> commands(groups.size());
	m_batches.clear();
	for (uint32_t g = 0; g < (uint32_t)groups.size(); g++)
	{
		DrawGroup& group = groups[g];
		uint32_t nFirstSlot = (uint32_t)objects.size();
		for (GPUObject& object : group.objects)
		{
			object.Draw.x = g;
			object.Draw.y = nFirstSlot;
			objects.push_back(object);
		}
		VkDrawIndexedIndirectCommand& command = commands[g];
		command.indexCount = group.nIndexCount;
		command.instanceCount = 0;			// カリングの compute シェーダーが数える
		command.firstIndex = group.nFirstIndex;
		command.vertexOffset = group.nVertexOffset;
		command.firstInstance = nFirstSlot;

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

	// GPU が毎フレーム読むものは GPU 専用のメモリに置く
	if (!CreateDeviceLocalBuffer(m_vertexData.size() * sizeof(float), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, m_vertexData.data(),
			&m_vertexBuffer.buffer, &m_vertexBuffer.memory)
		|| !CreateDeviceLocalBuffer(m_indexData.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, m_indexData.data(),
			&m_indexBuffer.buffer, &m_indexBuffer.memory)
		|| !CreateDeviceLocalBuffer(objects.size() * sizeof(GPUObject), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, objects.data(),
			&m_objectBuffer.buffer, &m_objectBuffer.memory)
		|| !CreateDeviceLocalBuffer(templates.size() * sizeof(VkDrawIndexedIndirectCommand), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, templates.data(),
			&m_drawTemplateBuffer.buffer, &m_drawTemplateBuffer.memory))
	{
		return false;
	}
	// CPU 側のコピーはもう要らない
	std::vector<float>().swap(m_vertexData);
	std::vector<uint32_t>().swap(m_indexData);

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

	// 前のフレームで見えていたか。最初は 0 なので、最初のフレームは late パスですべて判定する
	std::vector<uint32_t> visibility(m_nObjectCount, 0);
	if (!CreateDeviceLocalBuffer(visibility.size() * sizeof(uint32_t), VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, visibility.data(),
		&m_visibilityBuffer.buffer, &m_visibilityBuffer.memory))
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

	// テクスチャごとのデスクリプタセット (SceneUniforms、テクスチャ、物体データ、インスタンスの物体番号)
	for (MDKTexture& texture : m_textures)
	{
		if (texture.view == VK_NULL_HANDLE || !AllocateDescriptorSet(texture.view, &texture.descriptorSet))
		{
			return false;
		}
	}

	return true;
}

bool CMDKScene::LoadShader(HINSTANCE hInst, int nResID, char** ppBuf)
{
	HRSRC hRes = ::FindResourceA(hInst, MAKEINTRESOURCEA(nResID), "TEXTFILE");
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
		::FreeResource(hMem);
		return false;
	}

	char* pBuf = new char[dwSize + 1];

	if (pBuf == NULL)
	{
		::FreeResource(hMem);
		return false;
	}

	strncpy_s(pBuf, dwSize + 1, (char*)pMem, (size_t)dwSize);

	pBuf[dwSize] = '\0';
	*ppBuf = pBuf;

	::FreeResource(hMem);

	return true;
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
	}

	vkDestroyShaderModule(m_context.device, vertShader, NULL);
	vkDestroyShaderModule(m_context.device, fragShader, NULL);

	return bResult;
}

// テクスチャごとにデスクリプタセットを 1 つ使う。足りなくなったら MAX_TEXTURES を増やす
static const uint32_t MAX_TEXTURES = 64;

bool CMDKScene::CreateDescriptorPool()
{
	// binding 0 : SceneUniforms, binding 1 : myTextureSampler, binding 2 : Objects (物体データ), binding 3 : Instances (インスタンスの物体番号)
	VkDescriptorSetLayoutBinding bindings[4] = {};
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

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = 4;
	layoutInfo.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(m_context.device, &layoutInfo, NULL, &m_descriptorSetLayout) != VK_SUCCESS)
	{
		return false;
	}

	VkDescriptorPoolSize poolSizes[3] = {
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_TEXTURES },
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_TEXTURES },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * MAX_TEXTURES },
	};
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = MAX_TEXTURES;
	poolInfo.poolSizeCount = 3;
	poolInfo.pPoolSizes = poolSizes;
	if (vkCreateDescriptorPool(m_context.device, &poolInfo, NULL, &m_descriptorPool) != VK_SUCCESS)
	{
		return false;
	}

	return true;
}

// SceneUniforms、view のテクスチャ、物体データ、インスタンスの物体番号を参照するデスクリプタセットを作る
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
	VkWriteDescriptorSet writes[4] = {};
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
	vkUpdateDescriptorSets(m_context.device, 4, writes, 0, NULL);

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
	VkPhysicalDeviceMemoryProperties memProperties;
	vkGetPhysicalDeviceMemoryProperties(m_context.physicalDevice, &memProperties);
	for (uint32_t i = 0; i < memProperties.memoryTypeCount; i++)
	{
		if ((nTypeBits & (1 << i)) && (memProperties.memoryTypes[i].propertyFlags & properties) == properties)
		{
			return i;
		}
	}
	return 0;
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

unsigned int CMDKScene::LoadTGAFromBuffer(char* buff, unsigned int nSize, unsigned char** ppbuf, unsigned short* psWidth, unsigned short* psHeight)
{
	int width, height, bpp, imageSize;
	unsigned char* targaImage;

	if (nSize < sizeof(TargaHeader))
	{
		return 0;
	}
	TargaHeader header;
	memcpy_s(&header, 18, buff, 18);
	width = (int)header.width;
	height = (int)header.height;
	imageSize = width * height * 4;
	bpp = header.bpp;
	if (bpp != 32)
	{
		return 0;
	}

	if (header.imageType != 2 && header.imageType != 10)
	{
		return 0;
	}
	char* pPos = buff + 18 + header.idLength;
	char* pEnd = buff + nSize;
	if (header.imageType == 2 && pEnd - pPos < imageSize)
	{
		return 0;
	}
	targaImage = new unsigned char[imageSize];
	if (!targaImage)
	{
		return 0;
	}
	int bytePerPixel = bpp / 8;
	if (header.imageType == 2)
	{
		errno_t err = memcpy_s(targaImage, imageSize, pPos, imageSize);
		if (err != 0) {
			delete[] targaImage;
			return 0;
		}
	}
	else
	{

		int nPixel = 0;
		int nPixelCount = width * height;
		while (nPixel < nPixelCount)
		{
			if (pPos >= pEnd)
			{
				delete[] targaImage;
				return 0;
			}
			unsigned char packet = (unsigned char)*pPos++;
			int count = (packet & 0x7F) + 1;
			bool bRepeat = (packet & 0x80) != 0;
			int nDataSize = bRepeat ? bytePerPixel : count * bytePerPixel;
			if (nPixel + count > nPixelCount || pEnd - pPos < nDataSize)
			{
				delete[] targaImage;
				return 0;
			}
			for (int i = 0; i < count; i++)
			{
				memcpy(targaImage + (nPixel + i) * bytePerPixel, bRepeat ? pPos : pPos + i * bytePerPixel, bytePerPixel);
			}
			pPos += nDataSize;
			nPixel += count;
		}
	}
	unsigned int temp;
	// swap BGR(A) to RGB(A)
	for (int i = 0; i < imageSize; i += bytePerPixel) {
		temp = targaImage[i];
		targaImage[i] = targaImage[i+2];
		targaImage[i+2] = temp;
	}
	*ppbuf = targaImage;
	*psWidth = width;
	*psHeight = height;

	return imageSize;
}

int CMDKScene::LoadObjFromBuffer(float fScale, char* buff, std::vector<unsigned int>& vertexIndices, std::vector<unsigned int>& uvIndices, std::vector<unsigned int>& normalIndices, std::vector<Vec3>& temp_vertices, std::vector<Vec2>& temp_uvs, std::vector<Vec3>& temp_normals, Vec3* pMax, Vec3* pMin)
{
	int nMode = 0;	// auto detect
	float fXmax, fXmin, fYmax, fYmin, fZmax, fZmin;
	fXmax = -FLT_MAX; fXmin = FLT_MAX; fYmax = -FLT_MAX; fYmin = FLT_MAX; fZmax = -FLT_MAX; fZmin = FLT_MAX;

	std::string str(buff);
	std::istringstream stream(str);
	std::string field;
	char delimiter = '\n';

	while (std::getline(stream, field, delimiter))
	{
		if (field.substr(0, 2) == "v ")
		{
			Vec3 vertex;
			int nPos = (int)field.find(' ', 0);
			std::string val = field.substr(nPos + 1);
			int res = sscanf_s(val.c_str(), "%f %f %f", &vertex.x, &vertex.y, &vertex.z);
			if (res != 3) return 0;

			vertex.x = vertex.x * fScale;
			vertex.y = vertex.y * fScale;
			vertex.z = vertex.z * fScale;

			if (vertex.x > fXmax) fXmax = vertex.x;
			if (vertex.x < fXmin) fXmin = vertex.x;
			if (vertex.y > fYmax) fYmax = vertex.y;
			if (vertex.y < fYmin) fYmin = vertex.y;
			if (vertex.z > fZmax) fZmax = vertex.z;
			if (vertex.z < fZmin) fZmin = vertex.z;
			temp_vertices.push_back(vertex);
		}
		else if (field.substr(0, 3) == "vt ")
		{
			Vec2 uv;
			int nPos = (int)field.find(' ', 0);
			std::string val = field.substr(nPos + 1);
			int res = sscanf_s(val.c_str(), "%f %f", &uv.x, &uv.y);
			if (res != 2) return 0;

			uv.y = -uv.y;
			temp_uvs.push_back(uv);
		}
		else if (field.substr(0, 3) == "vn ")
		{
			Vec3 normal;
			int nPos = (int)field.find(' ', 0);
			std::string val = field.substr(nPos + 1);
			int res = sscanf_s(val.c_str(), "%f %f %f", &normal.x, &normal.y, &normal.z);
			if (res != 3) return 0;

			temp_normals.push_back(normal);
		}
		else if (field.substr(0, 2) == "f ")
		{

			unsigned int vertexIndex[4], uvIndex[4], normalIndex[4];
			int nPos = (int)field.find(' ', 0);
			std::string val = field.substr(nPos + 1);
			int nCount = 0;

			if (nMode == 0 || nMode == 1)
			{
				int res = sscanf_s(val.c_str(), "%u/%u/%u %u/%u/%u %u/%u/%u %u/%u/%u", &vertexIndex[0], &uvIndex[0], &normalIndex[0], &vertexIndex[1], &uvIndex[1], &normalIndex[1], &vertexIndex[2], &uvIndex[2], &normalIndex[2], &vertexIndex[3], &uvIndex[3], &normalIndex[3]);
				if (res == 9 || res == 12)
				{
					nMode = 1;
					nCount = res / 3;
				}
			}
			if (nCount == 0 && (nMode == 0 || nMode == 2))
			{
				int res = sscanf_s(val.c_str(), "%u//%u %u//%u %u//%u %u//%u", &vertexIndex[0], &normalIndex[0], &vertexIndex[1], &normalIndex[1], &vertexIndex[2], &normalIndex[2], &vertexIndex[3], &normalIndex[3]);
				if (res == 6 || res == 8)
				{
					nMode = 2;
					nCount = res / 2;
				}
			}
			if (nCount == 0 && (nMode == 0 || nMode == 3))
			{
				int res = sscanf_s(val.c_str(), "%u/%u %u/%u %u/%u %u/%u", &vertexIndex[0], &uvIndex[0], &vertexIndex[1], &uvIndex[1], &vertexIndex[2], &uvIndex[2], &vertexIndex[3], &uvIndex[3]);
				if (res == 6 || res == 8)
				{
					nMode = 3;
					nCount = res / 2;
				}
			}
			if (nCount == 0)
			{
				return 0;
			}

			static const int triangles[2][3] = { { 0, 1, 2 }, { 0, 2, 3 } };
			for (int t = 0; t < nCount - 2; t++)
			{
				for (int k = 0; k < 3; k++)
				{
					int i = triangles[t][k];
					vertexIndices.push_back(vertexIndex[i] - 1);
					if (nMode != 2)
					{
						uvIndices.push_back(uvIndex[i] - 1);
					}
					if (nMode != 3)
					{
						normalIndices.push_back(normalIndex[i] - 1);
					}
				}
			}
		}
	
	}

	pMax->x = fXmax;
	pMax->y = fYmax;
	pMax->z = fZmax;
	pMin->x = fXmin;
	pMin->y = fYmin;
	pMin->z = fZmin;

	return nMode;
}

bool CMDKScene::ExtractObjModel(std::vector<unsigned int>& vertexIndices, std::vector<unsigned int>& uvIndices, std::vector<unsigned int>& normalIndices, std::vector<Vec3>& temp_vertices, std::vector<Vec2>& temp_uvs, std::vector<Vec3>& temp_normals, std::vector<Vec3>& out_vertices, std::vector<Vec2>& out_uvs, std::vector<Vec3>& out_normals)
{
	if (vertexIndices.size() == 0)
		return false;

	if (uvIndices.size() == 0)
	{
		for (unsigned int i = 0; i < vertexIndices.size(); i++) {

			// Get the indices of its attributes
			unsigned int vertexIndex = vertexIndices[i];
			unsigned int normalIndex = normalIndices[i];

			// Get the attributes thanks to the index
			Vec3 vertex = temp_vertices[vertexIndex];
			Vec2 uv = Vec2(0, 0);
			Vec3 normal = temp_normals[normalIndex];
			normal.normalize();
			// Put the attributes in buffers
			out_vertices.push_back(vertex);
			out_uvs.push_back(uv);
			out_normals.push_back(normal);
		}
	}
	else if (normalIndices.size() == 0)
	{
		for (unsigned int i = 0; i < vertexIndices.size(); i++) {

			// Get the indices of its attributes
			unsigned int vertexIndex = vertexIndices[i];
			unsigned int uvIndex = uvIndices[i];

			// Get the attributes thanks to the index
			Vec3 vertex = temp_vertices[vertexIndex];
			Vec2 uv = temp_uvs[uvIndex];
			Vec3 normal = Vec3(0, 0, 0);

			// Put the attributes in buffers
			out_vertices.push_back(vertex);
			out_uvs.push_back(uv);
			out_normals.push_back(normal);
		}
	}
	else
	{
		for (unsigned int i = 0; i < vertexIndices.size(); i++) {

			// Get the indices of its attributes
			unsigned int vertexIndex = vertexIndices[i];
			unsigned int uvIndex = uvIndices[i];
			unsigned int normalIndex = normalIndices[i];

			// Get the attributes thanks to the index
			Vec3 vertex = temp_vertices[vertexIndex];
			Vec2 uv = temp_uvs[uvIndex];
			Vec3 normal = temp_normals[normalIndex];

			// Put the attributes in buffers
			out_vertices.push_back(vertex);
			out_uvs.push_back(uv);
			out_normals.push_back(normal);
		}
	}

	return true;
}

bool CMDKScene::ReIndexObjModel(std::vector<Vec3>& in_vertices,
	std::vector<Vec2>& in_uvs,
	std::vector<Vec3>& in_normals,
	std::vector<unsigned short>& out_indices,
	std::vector<float>& out_vertices)
{
	std::map<PackedVertex, unsigned int> VertexToOutIndex;

	// For each input vertex
	for (unsigned int i = 0; i < in_vertices.size(); i++) {

		PackedVertex packed = { in_vertices[i], in_uvs[i], in_normals[i] };

		// Try to find a similar vertex in out_XXXX
		unsigned int index;
		bool found = getSimilarVertexIndex_fast(packed, VertexToOutIndex, index);

		if (found) { // A similar vertex is already in the VBO, use it instead !
			out_indices.push_back((unsigned short)index);
		}
		else { // If not, it needs to be added in the output data.

			out_vertices.push_back(in_vertices[i].x);
			out_vertices.push_back(in_vertices[i].y);
			out_vertices.push_back(in_vertices[i].z);
			out_vertices.push_back(in_normals[i].x);
			out_vertices.push_back(in_normals[i].y);
			out_vertices.push_back(in_normals[i].z);
			out_vertices.push_back(in_uvs[i].x);
			out_vertices.push_back(in_uvs[i].y);

			unsigned int newindex = (unsigned int)out_vertices.size() / 8 - 1;
			out_indices.push_back((unsigned short)newindex);
			VertexToOutIndex[packed] = newindex;
		}
	}

	return true;
}

bool CMDKScene::getSimilarVertexIndex_fast(PackedVertex& packed, std::map<PackedVertex, unsigned int>& VertexToOutIndex, unsigned int& result)
{
	std::map<PackedVertex, unsigned int>::iterator it = VertexToOutIndex.find(packed);
	if (it == VertexToOutIndex.end()) {
		return false;
	}
	else {
		result = it->second;
		return true;
	}
}

// カリング (cull.comp) と深度ピラミッド作成 (depthreduce.comp) のパイプラインを作る
bool CMDKScene::CreateComputePipelines()
{
	// cull.comp : 0 物体データ, 1 間接描画コマンド, 2 見えていたか, 3 統計, 4 深度ピラミッド, 5 インスタンスの物体番号
	VkDescriptorSetLayoutBinding cullBindings[6] = {};
	for (uint32_t i = 0; i < 6; i++)
	{
		cullBindings[i].binding = i;
		cullBindings[i].descriptorType = (i == 4) ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
		cullBindings[i].descriptorCount = 1;
		cullBindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
	}
	VkDescriptorSetLayoutCreateInfo setLayoutInfo = {};
	setLayoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	setLayoutInfo.bindingCount = 6;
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

bool CMDKScene::SetDepthTarget(VkImage depthImage, VkImageView depthView, VkExtent2D extent)
{
	ReleaseDepthTarget();
	m_depthImage = depthImage;
	m_depthView = depthView;
	return CreateDepthPyramid(extent);
}

void CMDKScene::ReleaseDepthTarget()
{
	DestroyDepthPyramid();
	m_depthImage = VK_NULL_HANDLE;
	m_depthView = VK_NULL_HANDLE;
}

// 深度ピラミッド (各ミップの 1 テクセルが、その範囲で一番奥の深度を持つ) と、それを使うデスクリプタセットを作る。
// 大きさは画面以下の 2 のべき乗にして、どのミップも前のミップのちょうど半分になるようにする
bool CMDKScene::CreateDepthPyramid(VkExtent2D extent)
{
	VkDevice device = m_context.device;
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
	imageInfo.arrayLayers = 1;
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
	viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
	viewInfo.format = VK_FORMAT_R32_SFLOAT;
	viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, m_nPyramidLevels, 0, 1 };
	if (vkCreateImageView(device, &viewInfo, NULL, &m_pyramidView) != VK_SUCCESS)
	{
		return false;
	}
	m_pyramidMipViews.resize(m_nPyramidLevels, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < m_nPyramidLevels; i++)
	{
		viewInfo.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1 };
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
	barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, m_nPyramidLevels, 0, 1 };
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	EndOneTimeCommands(commandBuffer);

	// デスクリプタセット : ミップごとの作成用 (m_nPyramidLevels 個) と、パスごとのカリング用 (2 個)
	VkDescriptorPoolSize poolSizes[3] = {
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, m_nPyramidLevels + MDK_PASS_COUNT },
		{ VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, m_nPyramidLevels },
		{ VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 5 * MDK_PASS_COUNT },
	};
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = m_nPyramidLevels + MDK_PASS_COUNT;
	poolInfo.poolSizeCount = 3;
	poolInfo.pPoolSizes = poolSizes;
	if (vkCreateDescriptorPool(device, &poolInfo, NULL, &m_pyramidPool) != VK_SUCCESS)
	{
		return false;
	}

	m_reduceSets.resize(m_nPyramidLevels, VK_NULL_HANDLE);
	for (uint32_t i = 0; i < m_nPyramidLevels; i++)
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

		// 0 番のミップは深度バッファ (early パスの後の DEPTH_STENCIL_READ_ONLY_OPTIMAL) から作る
		VkDescriptorImageInfo srcInfo = (i == 0)
			? VkDescriptorImageInfo{ m_reduceSampler, m_depthView, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL }
			: VkDescriptorImageInfo{ m_reduceSampler, m_pyramidMipViews[i - 1], VK_IMAGE_LAYOUT_GENERAL };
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

		VkDescriptorBufferInfo bufferInfos[6] = {
			{ m_objectBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ m_indirectBuffers[nPass].buffer, 0, VK_WHOLE_SIZE },
			{ m_visibilityBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ m_statsBuffer.buffer, 0, VK_WHOLE_SIZE },
			{ VK_NULL_HANDLE, 0, 0 },	// 4 は深度ピラミッド
			{ m_instanceBuffer.buffer, 0, VK_WHOLE_SIZE },
		};
		VkDescriptorImageInfo pyramidInfo = { m_reduceSampler, m_pyramidView, VK_IMAGE_LAYOUT_GENERAL };
		VkWriteDescriptorSet writes[6] = {};
		for (uint32_t i = 0; i < 6; i++)
		{
			writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
			writes[i].dstSet = m_cullSets[nPass];
			writes[i].dstBinding = i;
			writes[i].descriptorCount = 1;
			if (i != 4)
			{
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
				writes[i].pBufferInfo = &bufferInfos[i];
			}
			else
			{
				writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
				writes[i].pImageInfo = &pyramidInfo;
			}
		}
		vkUpdateDescriptorSets(device, 6, writes, 0, NULL);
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
	vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
		0, 1, &barrier, 0, NULL, 0, NULL);

	vkCmdFillBuffer(commandBuffer, m_statsBuffer.buffer, 0, VK_WHOLE_SIZE, 0);
	for (uint32_t nPass = 0; nPass < MDK_PASS_COUNT && m_nDrawCount > 0; nPass++)
	{
		VkBufferCopy region = { (VkDeviceSize)nPass * m_nDrawCount * sizeof(VkDrawIndexedIndirectCommand), 0,
			(VkDeviceSize)m_nDrawCount * sizeof(VkDrawIndexedIndirectCommand) };
		vkCmdCopyBuffer(commandBuffer, m_drawTemplateBuffer.buffer, m_indirectBuffers[nPass].buffer, 1, &region);
	}

	// 前のフレーム : 見えていたかの書き込み (compute)、深度ピラミッドの読み書き (compute)、
	//               間接描画コマンドの読み込み、インスタンスの物体番号の読み込み (頂点シェーダー)
	// 今のフレーム : 統計の 0 クリアと間接描画コマンドのコピー (transfer)
	barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
	barrier.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
	vkCmdPipelineBarrier(commandBuffer,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
		VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &barrier, 0, NULL, 0, NULL);
}

// 物体ごとに描くかどうかを compute シェーダーで決め、間接描画コマンドの instanceCount とインスタンスの物体番号を書く
void CMDKScene::Cull(VkCommandBuffer commandBuffer, MDKRenderPass pass)
{
	if (m_cullSets[pass] == VK_NULL_HANDLE)
	{
		return;
	}

	CullParams params = {};
	params.View = m_View;
	params.P00 = m_Projection[0][0];
	params.P11 = fabsf(m_Projection[1][1]);		// Vulkan 用に Y を反転しているので、元の正の値に戻す
	// perspectiveRH_ZO の [2][2] = f / (n - f), [3][2] = -f n / (f - n) から near と far を求める
	float A = m_Projection[2][2];
	float B = m_Projection[3][2];
	params.znear = B / A;
	params.zfar = B / (A + 1.0f);
	params.pyramidWidth = (float)m_nPyramidWidth;
	params.pyramidHeight = (float)m_nPyramidHeight;
	params.objectCount = m_nObjectCount;
	params.pass = (uint32_t)pass;
	params.modelMask = 0;
	for (int nType = 0; nType < MDK_MODEL_COUNT; nType++)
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

// early パスの深度バッファから深度ピラミッドを作る (レンダーパスの外で呼ぶ)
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

		vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_COMPUTE, m_reducePipelineLayout, 0, 1, &m_reduceSets[i], 0, NULL);
		vkCmdPushConstants(commandBuffer, m_reducePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(size), &size);
		vkCmdDispatch(commandBuffer, (nWidth + REDUCE_GROUP_SIZE - 1) / REDUCE_GROUP_SIZE, (nHeight + REDUCE_GROUP_SIZE - 1) / REDUCE_GROUP_SIZE, 1);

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
		barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, i, 1, 0, 1 };
		vkCmdPipelineBarrier(commandBuffer, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &barrier);
	}
}

// pass の間接描画コマンドで描く (レンダーパスの中で呼ぶ)。テクスチャごとに 1 回の vkCmdDrawIndexedIndirect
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

	const uint32_t nStride = sizeof(VkDrawIndexedIndirectCommand);
	VkBuffer indirectBuffer = m_indirectBuffers[pass].buffer;
	for (const MDKBatch& batch : m_batches)
	{
		// SceneUniforms, myTextureSampler, Objects and Instances
		vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_textures[batch.nTexture].descriptorSet, 0, NULL);

		VkDeviceSize nOffset = (VkDeviceSize)batch.nFirstDraw * nStride;
		uint32_t nRemaining = batch.nDrawCount;
		if (m_context.bMultiDrawIndirect)
		{
			// 1 回で描ける数 (maxDrawIndirectCount) を超える場合は分けて呼ぶ
			while (nRemaining > 0)
			{
				uint32_t nCount = (std::min)(nRemaining, m_context.nMaxDrawIndirectCount);
				vkCmdDrawIndexedIndirect(commandBuffer, indirectBuffer, nOffset, nCount, nStride);
				nOffset += (VkDeviceSize)nCount * nStride;
				nRemaining -= nCount;
			}
		}
		else
		{
			// multiDrawIndirect が使えなければ 1 つずつ呼ぶ
			for (uint32_t i = 0; i < nRemaining; i++)
			{
				vkCmdDrawIndexedIndirect(commandBuffer, indirectBuffer, nOffset + (VkDeviceSize)i * nStride, 1, nStride);
			}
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
	DestroyBuffer(&m_drawTemplateBuffer);
	DestroyBuffer(&m_instanceBuffer);
	for (int i = 0; i < MDK_PASS_COUNT; i++)
	{
		DestroyBuffer(&m_indirectBuffers[i]);
	}
	DestroyBuffer(&m_visibilityBuffer);
	DestroyBuffer(&m_statsBuffer);
	m_batches.clear();
	m_nObjectCount = 0;
	m_nDrawCount = 0;
	for (MDKModel& model : m_models)
	{
		model.items.clear();
		model.bLoaded = false;
	}

	for (MDKTexture& texture : m_textures)
	{
		vkDestroyImageView(device, texture.view, NULL);
		vkDestroyImage(device, texture.image, NULL);
		vkFreeMemory(device, texture.memory, NULL);
	}
	m_textures.clear();	// デスクリプタセットはプールと一緒に破棄される

	vkDestroyPipeline(device, m_pipeline, NULL);
	vkDestroyPipelineLayout(device, m_pipelineLayout, NULL);
	vkDestroyDescriptorPool(device, m_descriptorPool, NULL);
	vkDestroyDescriptorSetLayout(device, m_descriptorSetLayout, NULL);
	vkDestroySampler(device, m_sampler, NULL);
	vkDestroyBuffer(device, m_uniformBuffer, NULL);
	vkFreeMemory(device, m_uniformMemory, NULL);

	m_pipeline = VK_NULL_HANDLE;
	m_pipelineLayout = VK_NULL_HANDLE;
	m_descriptorPool = VK_NULL_HANDLE;
	m_descriptorSetLayout = VK_NULL_HANDLE;
	m_sampler = VK_NULL_HANDLE;
	m_uniformBuffer = VK_NULL_HANDLE;
	m_uniformMemory = VK_NULL_HANDLE;
}

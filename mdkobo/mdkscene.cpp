#include "pch.h"
#include "mdkgltf.h"
#include "mdkscene.h"
#include <glm/gtc/matrix_transform.hpp>
#include <glm/gtc/type_ptr.hpp>
#include <vector>
#include <string>
#include <sstream>
#include <cfloat>

#include "resource.h"

extern HINSTANCE g_hInst;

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

// シェーダーの DrawConstants (push_constant) と同じ並び。描画ごとに設定する
struct DrawConstants
{
	glm::mat4 M;
	glm::vec4 BaseColor;
};

static const glm::vec4 LIGHT_POSITION(4, 4, -4, 1);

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
{
	for (MDKModel& model : m_models)
	{
		model.bLoaded = false;
		model.bVisible = true;
		model.indexBuffer = { VK_NULL_HANDLE, VK_NULL_HANDLE };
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

	// Projection matrix : Vulkan は深度が 0..1 で、Y 軸が下向き
	glm::mat4 Projection = glm::perspectiveRH_ZO(glm::radians(45.0f), (float)nWidth / (float)nHeight, 0.1f, 100.0f);
	Projection[1][1] *= -1.0f;

	// Camera matrix
	glm::mat4 View = glm::lookAt(
		glm::vec3(4, 3, -3), // Camera is at (4,3,-3), in World Space
		glm::vec3(0, 0, 0), // and looks at the origin
		glm::vec3(0, 1, 0)  // Head is up (set to 0,-1,0 to look upside-down)
	);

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

	if (!LoadResourceModel(IDR_CUBE_OBJ, IDR_CUBE_TGA, &m_models[MDK_MODEL_RESOURCE]))
	{
		return false;
	}

	// glTF は読めなくても、リソースのモデルだけで続ける
	if (m_bglTFLoaded && !LoadglTFModel(&m_models[MDK_MODEL_GLTF]))
	{
		DestroyModel(&m_models[MDK_MODEL_GLTF]);
	}

	return true;
}

// GPU がユニフォームバッファを使っていないとき (フェンスを待った後) に呼ぶこと
void CMDKScene::SetViewProjection(const glm::mat4& View, const glm::mat4& Projection)
{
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

// 描画中のコマンドには影響しないので、フレームの間ならいつ呼んでもよい
void CMDKScene::SetModelVisible(MDKModelType type, bool bVisible)
{
	if (type < 0 || type >= MDK_MODEL_COUNT)
	{
		return;
	}
	m_models[type].bVisible = bVisible;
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
		bResult = vkCreateImageView(m_context.device, &viewInfo, NULL, &texture.view) == VK_SUCCESS
			&& AllocateDescriptorSet(texture.view, &texture.descriptorSet);
	}

	// 失敗しても Term で破棄できるように追加しておく
	*pnTexture = (uint32_t)m_textures.size();
	m_textures.push_back(texture);
	return bResult;
}

// 頂点データ (位置, 法線, UV を並べたもの) ごとに頂点バッファを作り、インデックスバッファを 1 つ作る。
// 描画中は GPU が毎フレーム読むので、GPU 専用のメモリ (DEVICE_LOCAL) に置く
bool CMDKScene::CreateModelBuffers(const std::vector<std::vector<float>>& vertices, const std::vector<uint32_t>& indices, MDKModel* pModel)
{
	for (const std::vector<float>& data : vertices)
	{
		MDKBuffer buffer = { VK_NULL_HANDLE, VK_NULL_HANDLE };
		bool bResult = !data.empty()
			&& CreateDeviceLocalBuffer(data.size() * sizeof(float), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, data.data(), &buffer.buffer, &buffer.memory);
		pModel->vertexBuffers.push_back(buffer);
		if (!bResult)
		{
			return false;
		}
	}

	if (indices.empty())
	{
		return false;
	}
	return CreateDeviceLocalBuffer(indices.size() * sizeof(uint32_t), VK_BUFFER_USAGE_INDEX_BUFFER_BIT, indices.data(),
		&pModel->indexBuffer.buffer, &pModel->indexBuffer.memory);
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

void CMDKScene::DestroyModel(MDKModel* pModel)
{
	VkDevice device = m_context.device;
	for (MDKBuffer& buffer : pModel->vertexBuffers)
	{
		vkDestroyBuffer(device, buffer.buffer, NULL);
		vkFreeMemory(device, buffer.memory, NULL);
	}
	pModel->vertexBuffers.clear();
	vkDestroyBuffer(device, pModel->indexBuffer.buffer, NULL);
	vkFreeMemory(device, pModel->indexBuffer.memory, NULL);
	pModel->indexBuffer = { VK_NULL_HANDLE, VK_NULL_HANDLE };
	pModel->items.clear();
	pModel->bLoaded = false;
}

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
	std::vector<std::vector<float>> indexed_vertices(1);
	if (!ReIndexObjModel(vertices, uvs, normals, indices, indexed_vertices[0]))
	{
		return false;
	}

	// glTF と同じ形 (uint32) にそろえる
	std::vector<uint32_t> indices32(indices.begin(), indices.end());
	if (!CreateModelBuffers(indexed_vertices, indices32, pModel))
	{
		return false;
	}

	MDKDrawItem item;
	item.nVertexBuffer = 0;
	item.nFirstIndex = 0;
	item.nIndexCount = (uint32_t)indices32.size();
	item.nTexture = nTexture;
	item.Model = glm::mat4(1.0f);
	item.BaseColor = glm::vec4(1.0f);
	pModel->items.push_back(item);

	pModel->bLoaded = true;
	return true;
}

// LoadglTF で読んだ glTF から GPU のデータを作る。
// 頂点データ (GetVertexData) ごとに頂点バッファを 1 つ作り、それを共有する primitive は同じバッファで描く
bool CMDKScene::LoadglTFModel(MDKModel* pModel)
{
	CMDKglTF* pglTF = CMDKglTF::GetInstance();

	// 頂点データを 位置(3), 法線(3), UV(2) の並びにする (ない要素は 0)
	int nVertexDataCount = pglTF->GetVertexDataCount();
	std::vector<std::vector<float>> vertices(nVertexDataCount);
	std::vector<MDKglTFVertexData> vertexData(nVertexDataCount);
	for (int i = 0; i < nVertexDataCount; i++)
	{
		MDKglTFVertexData& src = vertexData[i];
		if (!pglTF->GetVertexData(i, &src))
		{
			return false;
		}
		std::vector<float>& dst = vertices[i];
		dst.resize((size_t)src.nVertexCount * 8, 0.0f);
		for (unsigned int v = 0; v < src.nVertexCount; v++)
		{
			float* p = &dst[(size_t)v * 8];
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

	// 全 primitive のインデックスを 1 つにまとめ、メッシュ・primitive ごとの開始位置を覚えておく
	std::vector<uint32_t> indices;
	std::vector<std::vector<uint32_t>> firstIndex(pglTF->GetMeshCount());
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
			firstIndex[i].push_back((uint32_t)indices.size());
			if (primitive.pIndices != NULL)
			{
				indices.insert(indices.end(), primitive.pIndices, primitive.pIndices + primitive.nIndexCount);
			}
		}
	}

	// シーンのルートからノードをたどり、メッシュを持つノードの primitive を描画の単位にする
	std::vector<int> stack;
	for (int i = pglTF->GetRootNodeCount() - 1; i >= 0; i--)
	{
		stack.push_back(pglTF->GetRootNode(i));
	}
	std::vector<bool> visited(pglTF->GetNodeCount(), false);
	while (!stack.empty())
	{
		int nNode = stack.back();
		stack.pop_back();
		MDKglTFNode node;
		if (nNode < 0 || visited[nNode] || !pglTF->GetNode(nNode, &node))
		{
			continue;
		}
		visited[nNode] = true;
		for (int c = (int)node.nChildCount - 1; c >= 0; c--)
		{
			stack.push_back(node.pChildren[c]);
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

			MDKDrawItem item;
			item.nVertexBuffer = (uint32_t)primitive.nVertexData;
			item.nFirstIndex = firstIndex[node.nMesh][j];
			item.nIndexCount = primitive.nIndexCount;
			item.nTexture = 0;	// glTF のテクスチャはまだ使わない (白)
			item.Model = glm::make_mat4(node.worldMatrix);
			item.BaseColor = glm::vec4(1.0f);
			MDKglTFMaterial material;
			if (primitive.nMaterial >= 0 && pglTF->GetMaterial(primitive.nMaterial, &material))
			{
				item.BaseColor = glm::make_vec4(material.baseColorFactor);
			}
			pModel->items.push_back(item);
		}
	}

	if (pModel->items.empty())
	{
		return false;
	}
	if (!CreateModelBuffers(vertices, indices, pModel))
	{
		return false;
	}

	pModel->bLoaded = true;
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

	// 描画ごとに変わるモデル行列と色は push constant で渡す
	VkPushConstantRange pushConstant = { VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(DrawConstants) };
	VkPipelineLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
	layoutInfo.setLayoutCount = 1;
	layoutInfo.pSetLayouts = &m_descriptorSetLayout;
	layoutInfo.pushConstantRangeCount = 1;
	layoutInfo.pPushConstantRanges = &pushConstant;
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
	// binding 0 : SceneUniforms, binding 1 : myTextureSampler
	VkDescriptorSetLayoutBinding bindings[2] = {};
	bindings[0].binding = 0;
	bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
	bindings[0].descriptorCount = 1;
	bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
	bindings[1].binding = 1;
	bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
	bindings[1].descriptorCount = 1;
	bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

	VkDescriptorSetLayoutCreateInfo layoutInfo = {};
	layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
	layoutInfo.bindingCount = 2;
	layoutInfo.pBindings = bindings;
	if (vkCreateDescriptorSetLayout(m_context.device, &layoutInfo, NULL, &m_descriptorSetLayout) != VK_SUCCESS)
	{
		return false;
	}

	VkDescriptorPoolSize poolSizes[2] = {
		{ VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_TEXTURES },
		{ VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, MAX_TEXTURES },
	};
	VkDescriptorPoolCreateInfo poolInfo = {};
	poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
	poolInfo.maxSets = MAX_TEXTURES;
	poolInfo.poolSizeCount = 2;
	poolInfo.pPoolSizes = poolSizes;
	if (vkCreateDescriptorPool(m_context.device, &poolInfo, NULL, &m_descriptorPool) != VK_SUCCESS)
	{
		return false;
	}

	return true;
}

// SceneUniforms と view のテクスチャを参照するデスクリプタセットを作る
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
	VkWriteDescriptorSet writes[2] = {};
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
	vkUpdateDescriptorSets(m_context.device, 2, writes, 0, NULL);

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

void CMDKScene::Draw(VkCommandBuffer commandBuffer, VkExtent2D extent)
{
	// Use our shader (どのモデルも同じシェーダーで描く)
	vkCmdBindPipeline(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipeline);

	VkViewport viewport = { 0.0f, 0.0f, (float)extent.width, (float)extent.height, 0.0f, 1.0f };
	vkCmdSetViewport(commandBuffer, 0, 1, &viewport);
	VkRect2D scissor = { { 0, 0 }, extent };
	vkCmdSetScissor(commandBuffer, 0, 1, &scissor);

	for (const MDKModel& model : m_models)
	{
		if (!model.bLoaded || !model.bVisible)
		{
			continue;
		}

		vkCmdBindIndexBuffer(commandBuffer, model.indexBuffer.buffer, 0, VK_INDEX_TYPE_UINT32);
		uint32_t nBoundVertexBuffer = UINT32_MAX;
		uint32_t nBoundTexture = UINT32_MAX;
		for (const MDKDrawItem& item : model.items)
		{
			// 同じ頂点バッファやテクスチャが続くときは、バインドし直さない
			if (item.nVertexBuffer != nBoundVertexBuffer)
			{
				VkDeviceSize offset = 0;
				vkCmdBindVertexBuffers(commandBuffer, 0, 1, &model.vertexBuffers[item.nVertexBuffer].buffer, &offset);
				nBoundVertexBuffer = item.nVertexBuffer;
			}
			if (item.nTexture != nBoundTexture)
			{
				// SceneUniforms and myTextureSampler
				vkCmdBindDescriptorSets(commandBuffer, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout, 0, 1, &m_textures[item.nTexture].descriptorSet, 0, NULL);
				nBoundTexture = item.nTexture;
			}

			DrawConstants constants;
			constants.M = item.Model;
			constants.BaseColor = item.BaseColor;
			vkCmdPushConstants(commandBuffer, m_pipelineLayout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(constants), &constants);

			vkCmdDrawIndexed(commandBuffer, item.nIndexCount, 1, item.nFirstIndex, 0, 0);
		}
	}
}

void CMDKScene::Term()
{
	VkDevice device = m_context.device;
	for (MDKModel& model : m_models)
	{
		DestroyModel(&model);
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

#ifndef MDKSCENE_H
#define MDKSCENE_H

#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include <cmath>
#include <cstring>
#include <vector>
#include <map>

struct Vec2
{
	float x, y;

	Vec2() : x(0.0f), y(0.0f) {}
	Vec2(float fx, float fy) : x(fx), y(fy) {}
};

struct Vec3
{
	float x, y, z;

	Vec3() : x(0.0f), y(0.0f), z(0.0f) {}
	Vec3(float fx, float fy, float fz) : x(fx), y(fy), z(fz) {}

	void normalize()
	{
		float len = sqrtf(x * x + y * y + z * z);
		if (len > 0.0f)
		{
			x /= len;
			y /= len;
			z /= len;
		}
	}
};

struct PackedVertex
{
	Vec3 position;
	Vec2 uv;
	Vec3 normal;

	bool operator<(const PackedVertex& that) const
	{
		return memcmp((void*)this, (void*)&that, sizeof(PackedVertex)) > 0;
	}
};

// CMDKView が作成した Vulkan のオブジェクト
struct MDKVulkanContext
{
	VkPhysicalDevice physicalDevice;
	VkDevice device;
	VkQueue queue;
	VkCommandPool commandPool;
	VkRenderPass renderPass;
};

// 表示するモデルの種類。SetModelVisible で表示を切り替える
enum MDKModelType
{
	MDK_MODEL_RESOURCE = 0,		// リソースの立方体 (cube.txt + Cube.tga)
	MDK_MODEL_GLTF,				// コマンドラインで指定した glTF
	MDK_MODEL_COUNT
};

struct MDKBuffer
{
	VkBuffer buffer;
	VkDeviceMemory memory;
};

struct MDKTexture
{
	VkImage image;
	VkDeviceMemory memory;
	VkImageView view;
	VkDescriptorSet descriptorSet;		// SceneUniforms とこのテクスチャ
};

// vkCmdDrawIndexed 1 回分
struct MDKDrawItem
{
	uint32_t nVertexBuffer;				// MDKModel::vertexBuffers のインデックス
	uint32_t nFirstIndex;				// MDKModel::indexBuffer の中の位置
	uint32_t nIndexCount;
	uint32_t nTexture;					// CMDKScene::m_textures のインデックス
	glm::mat4 Model;					// モデルの中での変換 (glTF ではノードのワールド行列)
	glm::vec4 BaseColor;				// テクスチャの色に掛ける色
};

// 読み込んだモデル 1 つ分の GPU のデータ
struct MDKModel
{
	bool bLoaded;
	bool bVisible;
	std::vector<MDKBuffer> vertexBuffers;	// 位置(3), 法線(3), UV(2)。glTF では頂点データごとに 1 つ
	MDKBuffer indexBuffer;					// uint32。全 MDKDrawItem のインデックスを並べたもの
	std::vector<MDKDrawItem> items;
};

class CMDKScene
{
public:
	CMDKScene();
	virtual ~CMDKScene();

	bool LoadglTF(const TCHAR* pszName);
	bool Init(const MDKVulkanContext& context, int nWidth, int nHeight);
	void Draw(VkCommandBuffer commandBuffer, VkExtent2D extent);
	void Term();
	void SetViewProjection(const glm::mat4& View, const glm::mat4& Projection);

	// 表示の切り替え。位置と大きさはモデルのデータのまま (重なってもよい)
	bool IsModelLoaded(MDKModelType type) const;
	bool IsModelVisible(MDKModelType type) const;
	void SetModelVisible(MDKModelType type, bool bVisible);

private:
	MDKVulkanContext m_context;
	VkDescriptorSetLayout m_descriptorSetLayout;
	VkDescriptorPool m_descriptorPool;
	VkPipelineLayout m_pipelineLayout;
	VkPipeline m_pipeline;
	VkBuffer m_uniformBuffer;
	VkDeviceMemory m_uniformMemory;
	VkSampler m_sampler;
	std::vector<MDKTexture> m_textures;		// 0 番は白 1x1 (テクスチャのないマテリアル用)
	MDKModel m_models[MDK_MODEL_COUNT];
	bool m_bglTFLoaded;

	bool CreateTexture(const unsigned char* pPixels, uint32_t nWidth, uint32_t nHeight, uint32_t* pnTexture);
	bool LoadTexture(int nResID, uint32_t* pnTexture);
	bool LoadResourceModel(int nObjResID, int nTgaResID, MDKModel* pModel);
	bool LoadglTFModel(MDKModel* pModel);
	bool CreateModelBuffers(const std::vector<std::vector<float>>& vertices, const std::vector<uint32_t>& indices, MDKModel* pModel);
	void DestroyModel(MDKModel* pModel);
	bool LoadShader(HINSTANCE hInst, int nResID, char** ppBuf);
	bool LoadBinary(HINSTANCE hInst, int nResID, char** ppBuf, unsigned int* pnSize);
	VkShaderModule CreateShaderModule(int nResID);
	bool CreatePipeline(int nVertResID, int nFragResID);
	bool CreateDescriptorPool();
	bool AllocateDescriptorSet(VkImageView view, VkDescriptorSet* pDescriptorSet);
	bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory);
	bool CreateDeviceLocalBuffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory);
	uint32_t FindMemoryType(uint32_t nTypeBits, VkMemoryPropertyFlags properties);
	VkCommandBuffer BeginOneTimeCommands();
	void EndOneTimeCommands(VkCommandBuffer commandBuffer);
	unsigned int LoadTGAFromBuffer(char* buff, unsigned int nSize, unsigned char** ppbuf, unsigned short* psWidth, unsigned short* psHeight);
	int LoadObjFromBuffer(float fScale, char* buff, std::vector<unsigned int>& vertexIndices, std::vector<unsigned int>& uvIndices, std::vector<unsigned int>& normalIndices, std::vector<Vec3>& temp_vertices, std::vector<Vec2>& temp_uvs, std::vector<Vec3>& temp_normals, Vec3* pMax, Vec3* pMin);
	bool ExtractObjModel(std::vector<unsigned int>& vertexIndices, std::vector<unsigned int>& uvIndices, std::vector<unsigned int>& normalIndices, std::vector<Vec3>& temp_vertices, std::vector<Vec2>& temp_uvs, std::vector<Vec3>& temp_normals, std::vector<Vec3>& out_vertices, std::vector<Vec2>& out_uvs, std::vector<Vec3>& out_normals);
	bool ReIndexObjModel(std::vector<Vec3>& in_vertices, std::vector<Vec2>& in_uvs, std::vector<Vec3>& in_normals, std::vector<unsigned short>& out_indices, std::vector<float>& out_vertices);
	bool getSimilarVertexIndex_fast(PackedVertex& packed, std::map<PackedVertex, unsigned int>& VertexToOutIndex, unsigned int& result);
};

#endif //MDKSCENE_H

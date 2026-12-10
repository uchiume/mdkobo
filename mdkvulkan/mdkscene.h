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

// CMDKVulkan が作成した Vulkan のオブジェクトと、デバイスで使える機能
struct MDKVulkanContext
{
	VkPhysicalDevice physicalDevice;
	VkDevice device;
	VkQueue queue;
	VkCommandPool commandPool;
	VkRenderPass renderPass;			// グラフィックスパイプラインを作るためのレンダーパス (early / late の両方と互換)
	bool bMultiDrawIndirect;			// 1 回の vkCmdDrawIndexedIndirect で複数の描画ができる
	uint32_t nMaxDrawIndirectCount;		// 1 回の vkCmdDrawIndexedIndirect で描ける数
	bool bSamplerMinMax;				// MAX リダクションのサンプラーが使える (オクルージョンカリングに必要)
};

// 表示するモデルの種類。SetModelVisible で表示を切り替える
enum MDKModelType
{
	MDK_MODEL_RESOURCE = 0,		// リソースの立方体 (cube.txt + Cube.tga)
	MDK_MODEL_GLTF,				// コマンドラインで指定した glTF
	MDK_MODEL_COUNT
};

// 1 フレームの描画は 2 パスに分かれる
enum MDKRenderPass
{
	MDK_PASS_EARLY = 0,			// 前のフレームで見えていた物体を描く
	MDK_PASS_LATE,				// 深度ピラミッドで判定して、新しく見えるようになった物体を描く
	MDK_PASS_COUNT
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
	VkDescriptorSet descriptorSet;		// SceneUniforms、このテクスチャ、物体データ、インスタンスの物体番号
};

// 描画の単位 1 つ (= GPU の物体 1 つ)。形状とテクスチャが同じ物体は、1 つの間接描画コマンドのインスタンスとして描く
struct MDKDrawItem
{
	int32_t nVertexOffset;				// 共通の頂点バッファの中での開始位置 (頂点の数)
	uint32_t nFirstIndex;				// 共通のインデックスバッファの中での開始位置
	uint32_t nIndexCount;
	uint32_t nTexture;					// CMDKScene::m_textures のインデックス
	glm::mat4 Model;					// モデルの中での変換 (glTF ではノードのワールド行列)
	glm::vec4 BaseColor;				// テクスチャの色に掛ける色
	glm::vec4 Sphere;					// ワールド座標での境界球 (xyz = 中心, w = 半径)。カリングに使う
	// MSFT_lod : LOD グループ全体の境界球 (画面占有率を求める) と、この物体の LOD を描く画面占有率の範囲。
	// Lod = (下限, 上限 (負なら上限なし), LOD レベル, 0)。LOD グループに入っていない物体は (0, -1, 0, 0)
	glm::vec4 LodSphere;
	glm::vec4 Lod;
};

// 読み込んだモデル 1 つ分
struct MDKModel
{
	bool bLoaded;
	bool bVisible;
	std::vector<MDKDrawItem> items;
};

// テクスチャごとにまとめた間接描画コマンドの範囲 (テクスチャごとに vkCmdDrawIndexedIndirect を呼ぶ)
struct MDKBatch
{
	uint32_t nTexture;
	uint32_t nFirstDraw;
	uint32_t nDrawCount;
};

// カリングの結果 (前のフレームの値)
struct MDKCullStats
{
	uint32_t nObjects;					// 物体の数
	uint32_t nDrawnEarly;				// early パスで描いた数
	uint32_t nDrawnLate;				// late パスで描いた数
	uint32_t nFrustumCulled;			// 視錐台の外にあって描かなかった数
	uint32_t nLodSkipped;				// 別の LOD を描くので描かなかった数 (画面占有率が最後の値より小さくて描かなかった数も含む)
	uint32_t nOccluded;					// 隠れていて描かなかった数
	uint32_t nTriangles;				// 描いた三角形の数
	uint32_t nDrawCommands;				// 1 パスの間接描画コマンドの数 (= 形状とテクスチャの組み合わせの数)
	uint32_t nDrawCalls;				// インスタンスが 1 つ以上あった間接描画コマンドの数 (early と late の合計)
};

class CMDKScene
{
public:
	CMDKScene();
	virtual ~CMDKScene();

	bool LoadglTF(const TCHAR* pszName);
	bool Init(const MDKVulkanContext& context, int nWidth, int nHeight);
	void Term();
	void SetViewProjection(const glm::mat4& View, const glm::mat4& Projection);

	// 深度バッファ (スワップチェーンを作り直すたびに設定する)。深度ピラミッドを作り直す
	bool SetDepthTarget(VkImage depthImage, VkImageView depthView, VkExtent2D extent);
	void ReleaseDepthTarget();

	// 1 フレームの記録 : BeginFrame → Cull(EARLY) → [early のレンダーパス] Draw(EARLY)
	//                   → BuildDepthPyramid → Cull(LATE) → [late のレンダーパス] Draw(LATE)
	void BeginFrame(VkCommandBuffer commandBuffer);
	void Cull(VkCommandBuffer commandBuffer, MDKRenderPass pass);
	void Draw(VkCommandBuffer commandBuffer, VkExtent2D extent, MDKRenderPass pass);
	void BuildDepthPyramid(VkCommandBuffer commandBuffer);

	// フェンスを待った後 (BeginFrame の前) に呼ぶと、前のフレームの結果が得られる
	void GetCullStats(MDKCullStats* pStats) const;

	// オクルージョンカリングの ON / OFF (OFF のときは表示中のモデルをすべて描く)
	bool IsOcclusionCullingSupported() const;
	bool IsOcclusionCullingEnabled() const;
	void SetOcclusionCulling(bool bEnable);

	// 視錐台カリングの ON / OFF (境界球が視錐台の外にある物体を描かない)
	bool IsFrustumCullingEnabled() const;
	void SetFrustumCulling(bool bEnable);

	// MSFT_lod の LOD の切り替えの ON / OFF (OFF のときは LOD 0 だけを描く)
	bool IsLodEnabled() const;
	void SetLodEnabled(bool bEnable);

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
	glm::mat4 m_View;
	glm::mat4 m_Projection;

	// 全モデルの頂点 (位置(3), 法線(3), UV(2)) とインデックス。GPU に転送したら捨てる
	std::vector<float> m_vertexData;
	std::vector<uint32_t> m_indexData;

	// GPU 主導の描画のためのバッファ
	MDKBuffer m_vertexBuffer;
	MDKBuffer m_indexBuffer;
	MDKBuffer m_objectBuffer;					// 物体ごとのデータ (GPUObject)
	MDKBuffer m_indirectBuffers[MDK_PASS_COUNT];	// パスごとの間接描画コマンド (形状とテクスチャの組み合わせごとに 1 つ)
	MDKBuffer m_drawTemplateBuffer;				// instanceCount = 0 の間接描画コマンド (early, late の順)。毎フレームコピーする
	MDKBuffer m_instanceBuffer;					// インスタンスの物体番号 (early で物体数, late で物体数)
	MDKBuffer m_visibilityBuffer;				// 前のフレームで見えていたか (物体ごとに uint)
	MDKBuffer m_statsBuffer;					// カリングの統計 (CPU から読む)
	void* m_pStats;
	std::vector<MDKBatch> m_batches;
	uint32_t m_nObjectCount;
	uint32_t m_nDrawCount;						// 1 パスの間接描画コマンドの数
	bool m_bOcclusion;
	bool m_bFrustum;
	bool m_bLod;

	// カリング (compute)
	VkDescriptorSetLayout m_cullSetLayout;
	VkPipelineLayout m_cullPipelineLayout;
	VkPipeline m_cullPipeline;
	VkDescriptorSet m_cullSets[MDK_PASS_COUNT];

	// 深度ピラミッド (compute)
	VkDescriptorSetLayout m_reduceSetLayout;
	VkPipelineLayout m_reducePipelineLayout;
	VkPipeline m_reducePipeline;
	VkSampler m_reduceSampler;					// MAX リダクションのサンプラー
	VkDescriptorPool m_pyramidPool;				// 深度ピラミッドに関係するデスクリプタセット用 (作り直すたびに破棄する)
	VkImage m_depthImage;
	VkImageView m_depthView;
	VkImage m_pyramidImage;
	VkDeviceMemory m_pyramidMemory;
	VkImageView m_pyramidView;					// 全ミップ (カリングで読む)
	std::vector<VkImageView> m_pyramidMipViews;	// ミップごと (作るときに読み書きする)
	std::vector<VkDescriptorSet> m_reduceSets;
	uint32_t m_nPyramidWidth;
	uint32_t m_nPyramidHeight;
	uint32_t m_nPyramidLevels;

	bool CreateTexture(const unsigned char* pPixels, uint32_t nWidth, uint32_t nHeight, uint32_t* pnTexture);
	bool LoadTexture(int nResID, uint32_t* pnTexture);
	bool LoadResourceModel(int nObjResID, int nTgaResID, MDKModel* pModel);
	bool LoadglTFModel(MDKModel* pModel);
	bool BuildGPUScene();
	bool CreateComputePipelines();
	bool CreateComputePipeline(int nResID, VkPipelineLayout layout, VkPipeline* pPipeline);
	bool CreateDepthPyramid(VkExtent2D extent);
	void DestroyDepthPyramid();
	void DestroyBuffer(MDKBuffer* pBuffer);
	static glm::vec4 ComputeSphere(const glm::vec3& vMin, const glm::vec3& vMax, const glm::mat4& Model);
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

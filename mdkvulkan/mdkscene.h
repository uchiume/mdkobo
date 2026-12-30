#ifndef MDKSCENE_H
#define MDKSCENE_H

#include "mdkvulkan.h"
#include <vulkan/vulkan.h>
#include <glm/glm.hpp>
#include <cstring>
#include <string>
#include <vector>
#include <map>

struct MDKglTFVertexData;	// mdkgltf.h

// CMDKVulkan が作成した Vulkan のオブジェクトと、デバイスで使える機能
struct MDKVulkanContext
{
	VkPhysicalDevice physicalDevice;
	VkDevice device;
	VkQueue queue;
	VkCommandPool commandPool;
	VkRenderPass renderPass;			// グラフィックスパイプラインを作るためのレンダーパス (early / late の両方と互換。multiview)
	uint32_t nViewCount;				// multiview のビューの数 (1 : ウィンドウ、2 : 両目)
	bool bMultiDrawIndirect;			// 1 回の vkCmdDrawIndexedIndirect で複数の描画ができる
	uint32_t nMaxDrawIndirectCount;		// 1 回の vkCmdDrawIndexedIndirect で描ける数
	bool bSamplerMinMax;				// MAX リダクションのサンプラーが使える (オクルージョンカリングに必要)
	bool bTextureCompressionBC;			// BC1 - BC3 (DDS の DXT1, DXT3, DXT5) のテクスチャが使える
	bool bMemoryBudget;					// VK_EXT_memory_budget でメモリのヒープごとの予算と使用量が分かる
};

// 表示するモデルの番号。SetModelVisible で表示を切り替える。
// 0 番はリソースの立方体、1 番から順に SetglTFFiles で指定した glTF ファイル
enum MDKModelType
{
	MDK_MODEL_RESOURCE = 0,		// リソースの立方体 (mdkgltf.dll のリソースの Cube.gltf)
	MDK_MODEL_GLTF,				// 最初の glTF ファイル (2 つ目以降は MDK_MODEL_GLTF + 1, + 2, ...)
	MDK_MAX_MODELS = 32			// モデルの数の上限 (カリングで、表示するモデルを 32 ビットのマスクで渡すため)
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
	glm::mat4 Model;					// ワールド座標への変換 (シーンの配置 * glTF のノードのワールド行列)
	glm::vec4 BaseColor;				// テクスチャの色に掛ける色 (w : 不透明度。半透明でなければ 1)
	bool bTransparent;					// 半透明 (glTF の alphaMode が BLEND)。不透明の物体の後に、奥から順に描く
	glm::vec4 Sphere;					// ワールド座標での境界球 (xyz = 中心, w = 半径)。カリングに使う
	// MSFT_lod : LOD グループ全体の境界球 (画面占有率を求める) と、この物体の LOD を描く画面占有率の範囲。
	// Lod = (下限, 上限 (負なら上限なし), LOD レベル, 0)。LOD グループに入っていない物体は (0, -1, 0, 0)
	glm::vec4 LodSphere;
	glm::vec4 Lod;
	// アニメーション : 動く可能性のある物体 (glTF のアニメーションが動かすノードか、その子孫のノードの物体) は、
	// そのノードの番号と、境界球を計算し直すための形状の範囲 (モデル座標の AABB)。動かない物体は nAnimatedNode = -1
	int nAnimatedNode;
	glm::vec3 vLocalMin;
	glm::vec3 vLocalMax;
	// スキン : スキン付きの形状 (CMDKScene::m_skinShapes のインデックス)。スキンがなければ -1。
	// スキン付きの物体は skin.comp が動かした頂点 (glTF のモデル座標) を描くので、Model はシーンの配置だけ
	int nSkinShape;
	int nNode;							// この物体の glTF のノード (ノード単位の表示の切り替えに使う)
};

// スキン付きの形状 1 つ (glTF の頂点データと skin の組み合わせ)。ポーズが変わると skin.comp がこの頂点を動かして、
// 頂点バッファのスキン用の部分に書く。同じ組み合わせの primitive は、インデックスが違っても同じ頂点を使う
struct MDKSkinShape
{
	int nModel;							// モデルの番号 (MDKModelType)
	int nVertexData;					// glTF の頂点データ
	int nSkin;							// glTF の skin
	int32_t nBaseVertexOffset;			// 頂点バッファの中の、元の頂点 (UV をスキン用の部分にコピーする)
	uint32_t nSourceFirst;				// skin.comp が読む元の頂点 (m_skinSourceBuffer) の最初の頂点
	uint32_t nDestFirst;				// 頂点バッファのスキン用の部分の中の、最初の頂点
	uint32_t nVertexCount;
	// joint ごとに、その joint で動く頂点に inverseBindMatrix を掛けた範囲 (AABB)。動かす頂点がなければ min > max。
	// joint のワールド行列でこの範囲を動かして合わせれば、どのポーズでも頂点がその中に入る (カリング用)。
	// joint の数より 1 つ多く、最後はウェイトのない (動かない) 頂点の範囲
	std::vector<glm::vec3> jointMin;
	std::vector<glm::vec3> jointMax;
	glm::vec4 Sphere;					// 今のポーズの境界球 (ワールド座標)
	glm::vec3 vWorldMin;				// 今のポーズの範囲 (ワールド座標の AABB)
	glm::vec3 vWorldMax;
};

// 読み込んだモデル 1 つ分
struct MDKModel
{
	bool bLoaded;
	bool bVisible;
	glm::vec3 vMin;					// モデル全体の範囲 (ワールド座標の AABB。bLoaded のときだけ有効)
	glm::vec3 vMax;
	std::vector<MDKDrawItem> items;

	// アニメーションとスキン。CMDKglTF の中のこのモデルの番号 (SelectModel で選ぶ。読めなかったら -1)
	int nglTFModel;
	int nAnimationCount;				// glTF のアニメーションの数 (動く物体がなければ 0)
	std::vector<uint32_t> skinJointFirst;	// glTF の skin -> m_jointMatrices の中の joint 0 の位置 (使えない skin は UINT32_MAX)

	// ノード単位の表示 (KHR_node_visibility と SetNodeVisible)。glTF のノードの数だけある。
	// 表示するのは、ノード自身とたどってきた親 (MSFT_lod の LOD ノードは元のノード) がすべて表示のとき
	std::vector<bool> nodeVisible;			// ノード自身の表示の状態
	std::vector<int> nodeParent;			// たどってきた親 (ルートとたどらなかったノードは -1)
	std::vector<int> nodeOrder;				// たどった順 (親が子より先)
};

// テクスチャごとにまとめた間接描画コマンドの範囲 (テクスチャごとに vkCmdDrawIndexedIndirect を呼ぶ)
struct MDKBatch
{
	uint32_t nTexture;
	uint32_t nFirstDraw;
	uint32_t nDrawCount;
};

// 半透明の物体 1 つ分。並べ替えて描くので、形状が同じでも物体ごとに 1 つの間接描画コマンドを使う
struct MDKTransparentDraw
{
	uint32_t nTexture;
	uint32_t nDraw;						// 間接描画コマンドの番号
	glm::vec3 center;					// 並べ替えに使う位置 (ワールド座標の境界球の中心)
	bool bMirrored;						// 鏡映を含む変換で、三角形の表と裏が入れ替わっている
};

// アニメーションで動く可能性のある物体 1 つ分
struct MDKAnimatedObject
{
	uint32_t nObject;					// GPU の物体の番号 (m_objectBuffer の中の位置)
	int nModel;							// モデルの番号 (MDKModelType)
	int nNode;							// 位置を決める glTF のノード
	glm::vec3 vLocalMin;				// 形状の範囲 (モデル座標の AABB)
	glm::vec3 vLocalMax;
	bool bTransparent;					// 半透明 (並べ替えの位置 MDKTransparentDraw::center も更新する)
	int nSkinShape;						// スキン付きの形状 (なければ -1)。M はシーンの配置のままで、境界球は形状のもの
};

// GPU の物体データ (GPUObject) の先頭の部分。アニメーションで変わる M と Sphere を、間の BaseColor ごと送る
struct MDKObjectTransform
{
	glm::mat4 M;
	glm::vec4 BaseColor;
	glm::vec4 Sphere;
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
	uint64_t nHostBufferBytes;			// VRAM に入らず、メインメモリに置いた頂点・インデックスのバッファの大きさ (バイト)
};

class CMDKScene
{
public:
	// multiview で 1 つ (ウィンドウ) または 2 つ (両目) のビューを描く。シェーダは gl_ViewIndex でビューごとの行列を選ぶ
	static const uint32_t MAX_VIEWS = 2;

	CMDKScene();
	virtual ~CMDKScene();

	// 表示する glTF ファイル (Init で読む)。リソースの立方体の後に、この順でモデル 1, 2, ... になる。
	// 空ならリソースの立方体だけを表示する。MDK_MAX_MODELS - 1 個まで (それより後は読まない)
	void SetglTFFiles(const std::vector<std::basic_string<TCHAR>>& files) { m_glTFFiles = files; }
	// シーンの配置 (全モデルに掛けるワールド変換) とライト (空ならデフォルトのライト)。Init の前に設定する
	void SetWorld(const glm::mat4& World) { m_World = World; }
	void SetLights(const std::vector<MDKLight>& lights) { m_lights = lights; }
	bool Init(const MDKVulkanContext& context);
	void Term();
	// ビューごとのビュー行列と射影行列 (Vulkan 用 : 深度 0..1、Y 軸が下向き)。
	// ビューが 1 つのときは、2 番目にも同じ行列を入れる
	void SetViewProjection(const glm::mat4 Views[MAX_VIEWS], const glm::mat4 Projections[MAX_VIEWS]);

	// 深度バッファ (ビューごとのレイヤーの配列画像) と、ビューごとのレイヤーの 2D ビュー (nViewCount 個)。
	// ビューごとの深度ピラミッドを作り直す
	bool SetDepthTarget(VkImage depthImage, const VkImageView depthViews[MAX_VIEWS], VkExtent2D extent);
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

	// 表示の切り替え。nModel はモデルの番号 (MDKModelType)。
	// 位置と大きさはモデルのデータにシーンの配置 (m_World) を掛けたもの (重なってもよい)
	bool IsModelLoaded(int nModel) const;
	bool IsModelVisible(int nModel) const;
	bool GetVisibleBounds(glm::vec3* pMin, glm::vec3* pMax) const;
	void SetModelVisible(int nModel, bool bVisible);

	// ノード単位の表示の切り替え。nglTFModel は CMDKglTF の中のモデルの番号、nNode は glTF のノード。
	// 初めはファイルの KHR_node_visibility の値 (なければ表示)。非表示のノードは子孫も描かない (子孫の状態は変えない)
	bool IsNodeVisible(int nglTFModel, int nNode) const;
	void SetNodeVisible(int nglTFModel, int nNode, bool bVisible);
	// nglTFModel を読んだモデルの番号 (MDKModelType)。なければ -1
	int FindModel(int nglTFModel) const;

	// アニメーション。モデルごとのアニメーションの数の最大 (アニメーションがなければ 0)
	int GetAnimationCount() const;
	// 各モデルのアニメーション nAnimation を、再生開始から dTime 秒の姿勢にする (モデルごとに、そのアニメーションの長さで繰り返す)。
	// nAnimation 番のアニメーションがないモデルは動かさない。
	// 動く物体の位置と境界球を CPU で計算し直し、GPU には次の BeginFrame で送る
	bool UpdateAnimation(int nAnimation, double dTime);

private:
	MDKVulkanContext m_context;
	VkDescriptorSetLayout m_descriptorSetLayout;
	VkDescriptorPool m_descriptorPool;
	VkPipelineLayout m_pipelineLayout;
	VkPipeline m_pipeline;						// 不透明の物体
	VkPipeline m_transparentPipelines[2];		// 半透明の物体 (0 : 裏面だけ、1 : 表面だけを描く)
	VkBuffer m_uniformBuffer;
	VkDeviceMemory m_uniformMemory;
	MDKBuffer m_cullUniformBuffer;				// カリングの視錐台・LOD の視点など (CullUniforms)。SetViewProjection で書き換える
	VkSampler m_sampler;
	std::vector<MDKTexture> m_textures;		// 0 番は白 1x1 (テクスチャのないマテリアル用)
	std::vector<MDKModel> m_models;			// 0 番はリソースの立方体、1 番から glTF ファイル (MDKModelType)
	std::vector<std::basic_string<TCHAR>> m_glTFFiles;
	glm::mat4 m_World;						// シーンの配置 (全モデルに掛けるワールド変換)
	std::vector<MDKLight> m_lights;			// ライト (ワールド座標)。Init で、空ならデフォルトのライトを入れる
	glm::mat4 m_Views[MAX_VIEWS];
	glm::mat4 m_Projections[MAX_VIEWS];

	// 全モデルの頂点 (位置(3), 法線(3), UV(2)) とインデックス。GPU に転送したら捨てる
	std::vector<float> m_vertexData;
	std::vector<uint32_t> m_indexData;

	// GPU 主導の描画のためのバッファ
	MDKBuffer m_vertexBuffer;
	MDKBuffer m_indexBuffer;
	MDKBuffer m_objectBuffer;					// 物体ごとのデータ (GPUObject)
	MDKBuffer m_lightBuffer;					// ライト (GPULight)
	MDKBuffer m_indirectBuffers[MDK_PASS_COUNT];	// パスごとの間接描画コマンド (形状とテクスチャの組み合わせごとに 1 つ)
	MDKBuffer m_drawTemplateBuffer;				// instanceCount = 0 の間接描画コマンド (early, late の順)。毎フレームコピーする
	MDKBuffer m_instanceBuffer;					// インスタンスの物体番号 (early で物体数, late で物体数)
	MDKBuffer m_visibilityBuffer;				// 前のフレームで見えていたか (物体ごとに uint)
	MDKBuffer m_statsBuffer;					// カリングの統計 (CPU から読む)
	void* m_pStats;
	std::vector<MDKBatch> m_batches;			// 不透明の物体
	std::vector<MDKTransparentDraw> m_transparentDraws;	// 半透明の物体 (Draw で奥から順に並べ替える)
	uint32_t m_nObjectCount;

	// ノード単位の表示。物体ごとの (モデルの番号, ノード) と、非表示の物体のビット (物体 i はワード i / 32 のビット i % 32)。
	// ビットはメインメモリのバッファに置いてマップしたまま、変わったら BeginFrame で書き、カリングの compute シェーダーが読む
	std::vector<std::pair<int, int>> m_objectNodes;
	std::vector<uint32_t> m_hiddenBits;
	MDKBuffer m_hiddenBuffer;
	void* m_pHiddenBuffer;
	bool m_bHiddenChanged;

	// アニメーション (全モデルの分)
	int m_nAnimationCount;						// モデルごとのアニメーションの数の最大
	std::vector<MDKAnimatedObject> m_animatedObjects;
	std::vector<MDKObjectTransform> m_animatedTransforms;	// m_animatedObjects と同じ並びの、GPU に送るデータ
	// 間接描画コマンドの番号 -> その半透明の物体の m_animatedObjects の番号 (-1 は動かない)。
	// m_transparentDraws は Draw で並べ替わるので、コマンドの番号で探す。動く半透明の物体がなければ空
	std::vector<int> m_transparentAnimated;
	MDKBuffer m_animationStaging;				// m_animatedTransforms を GPU に送るためのバッファ (メインメモリ)
	void* m_pAnimationStaging;					// m_animationStaging をマップしたアドレス
	bool m_bAnimationChanged;					// UpdateAnimation で変わり、まだ GPU に送っていない

	// スキン (全モデルの分。joint はモデルごとの MDKModel::skinJointFirst から)
	std::vector<MDKSkinShape> m_skinShapes;
	std::vector<glm::mat4> m_jointMatrices;		// joint のワールド行列 * inverseBindMatrix (skin.comp が使う。glTF のモデル座標)
	std::vector<glm::mat4> m_jointWorlds;		// シーンの配置 * joint のワールド行列 (境界球の計算に使う)
	std::vector<uint32_t> m_skinSource;			// skin.comp が読む元の頂点 (1 頂点 12 ワード)。GPU に転送したら捨てる
	uint32_t m_nSkinDestVertex;					// 頂点バッファの中の、スキン用の部分の最初の頂点
	uint32_t m_nSkinDestCount;					// スキン用の部分の頂点の数
	MDKBuffer m_skinSourceBuffer;
	MDKBuffer m_jointBuffer;					// m_jointMatrices (メインメモリ。マップしたまま、BeginFrame で書く)
	void* m_pJointBuffer;
	bool m_bSkinChanged;						// joint 行列が変わり、まだ skin.comp で頂点を動かしていない
	VkDescriptorSetLayout m_skinSetLayout;
	VkPipelineLayout m_skinPipelineLayout;
	VkPipeline m_skinPipeline;
	VkDescriptorPool m_skinPool;
	VkDescriptorSet m_skinSet;

	uint32_t m_nDrawCount;						// 1 パスの間接描画コマンドの数
	VkDeviceSize m_nHostBufferBytes;			// VRAM に入らず、メインメモリに置いたバッファの大きさ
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
	VkImageView m_depthViews[MAX_VIEWS];		// ビューごとのレイヤー
	VkImage m_pyramidImage;						// ビューごとの深度ピラミッド (レイヤー 0 が左目、1 が右目)
	VkDeviceMemory m_pyramidMemory;
	VkImageView m_pyramidView;					// 全ミップ・全ビューの配列 (カリングで読む)
	std::vector<VkImageView> m_pyramidMipViews;	// ミップとビューごと (ミップ * nViewCount + ビュー。作るときに読み書きする)
	std::vector<VkDescriptorSet> m_reduceSets;	// m_pyramidMipViews と同じ並び
	uint32_t m_nPyramidWidth;
	uint32_t m_nPyramidHeight;
	uint32_t m_nPyramidLevels;

	bool CreateTexture(VkFormat format, uint32_t nWidth, uint32_t nHeight, uint32_t nMipCount, const void* pData, VkDeviceSize nDataSize, uint32_t* pnTexture);
	bool LoadModel(int nModel, const TCHAR* pszFile, bool bResource);
	bool LoadglTFModel(int nModel);
	int AddSkinShape(int nModel, const MDKglTFVertexData& vertex, int nVertexData, int nSkin, int32_t nBaseVertexOffset);
	void UpdateSkinMatrices(int nModel);
	void UpdateSkinBounds(MDKSkinShape& shape) const;
	bool BuildGPUScene();
	void UpdateHiddenBits();
	bool CreateSkinning();
	void Skin(VkCommandBuffer commandBuffer);
	bool CreateLightBuffer();
	bool CreateComputePipelines();
	bool CreateComputePipeline(int nResID, VkPipelineLayout layout, VkPipeline* pPipeline);
	bool CreateDepthPyramid(VkExtent2D extent);
	void DestroyDepthPyramid();
	void DestroyBuffer(MDKBuffer* pBuffer);
	static glm::vec4 ComputeSphere(const glm::vec3& vMin, const glm::vec3& vMax, const glm::mat4& Model, glm::vec3* pWorldMin, glm::vec3* pWorldMax);
	bool LoadBinary(HINSTANCE hInst, int nResID, char** ppBuf, unsigned int* pnSize);
	VkShaderModule CreateShaderModule(int nResID);
	bool CreatePipeline(int nVertResID, int nFragResID);
	void DrawIndirect(VkCommandBuffer commandBuffer, VkBuffer indirectBuffer, uint32_t nFirstDraw, uint32_t nDrawCount);
	void DrawTransparent(VkCommandBuffer commandBuffer, VkBuffer indirectBuffer);
	bool CreateDescriptorSetLayout();
	bool CreateDescriptorPool(uint32_t nSets);
	bool AllocateDescriptorSet(VkImageView view, VkDescriptorSet* pDescriptorSet);
	bool CreateBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags properties, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory);
	bool CreateDeviceLocalBuffer(VkDeviceSize size, VkBufferUsageFlags usage, const void* pData, VkBuffer* pBuffer, VkDeviceMemory* pMemory);
	bool CreateGeometryBuffer(const char* pszName, VkDeviceSize size, VkBufferUsageFlags usage, const void* pData, MDKBuffer* pBuffer);
	bool HasDeviceLocalBudget(uint32_t nMemoryType, VkDeviceSize size);
	uint32_t FindMemoryType(uint32_t nTypeBits, VkMemoryPropertyFlags properties);
	bool FindMemoryTypeIndex(uint32_t nTypeBits, VkMemoryPropertyFlags properties, uint32_t* pnIndex);
	VkCommandBuffer BeginOneTimeCommands();
	void EndOneTimeCommands(VkCommandBuffer commandBuffer);
};

#endif

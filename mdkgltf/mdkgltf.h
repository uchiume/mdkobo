#ifdef MDKGLTF_EXPORTS
#define MDKGLTF_API __declspec(dllexport)
#else
#define MDKGLTF_API __declspec(dllimport)
#endif

#if __EMSCRIPTEN__
#include <filesystem>
namespace fs = std::__fs::filesystem;
#else
#if ((defined(_MSVC_LANG) && _MSVC_LANG >= 201703L) || __cplusplus >= 201703L)
#include <filesystem>
namespace fs = std::filesystem;
#elif ((defined(_MSVC_LANG) && _MSVC_LANG >= 201402L) || __cplusplus >= 201402L)
#include <experimental/filesystem>
namespace fs = std::experimental::filesystem;
#else
#error "Unsupported C++ standard"
#endif
#endif

// mdkobo は glTF SDK をリンクしないので、DLL の境界では glTF SDK や STL の型を使わない。
// 文字列や配列のポインタは CMDKglTF が持っているデータを指す。次に LoadglTF を呼ぶまで有効。

// テクスチャのインデックスは glTF の textures のインデックス。テクスチャがなければ -1

enum MDKglTFAlphaMode
{
	MDKGLTF_ALPHA_OPAQUE = 0,
	MDKGLTF_ALPHA_MASK,
	MDKGLTF_ALPHA_BLEND
};

// glTF の material
struct MDKglTFMaterial
{
	const char* pszName;				// UTF-8 (名前がなければ "")

	// pbrMetallicRoughness
	float baseColorFactor[4];			// RGBA
	int nBaseColorTexture;
	int nBaseColorTexCoord;				// 使う TEXCOORD_n の n
	float metallicFactor;
	float roughnessFactor;
	int nMetallicRoughnessTexture;
	int nMetallicRoughnessTexCoord;

	int nNormalTexture;
	int nNormalTexCoord;
	float normalScale;
	int nOcclusionTexture;
	int nOcclusionTexCoord;
	float occlusionStrength;
	int nEmissiveTexture;
	int nEmissiveTexCoord;
	float emissiveFactor[3];			// RGB

	MDKglTFAlphaMode alphaMode;
	float alphaCutoff;
	bool bDoubleSided;
};

// 頂点データ。glTF では複数の primitive が同じ頂点データ (accessor) を共有できるので、
// 同じ accessor の組み合わせは 1 つにまとめてある
struct MDKglTFVertexData
{
	unsigned int nVertexCount;
	const float* pPositions;			// POSITION   : xyz * nVertexCount
	const float* pNormals;				// NORMAL     : xyz * nVertexCount (なければ NULL)
	const float* pTexCoords;			// TEXCOORD_0 : uv  * nVertexCount (なければ NULL)
};

// glTF の mesh.primitives の 1 つ
struct MDKglTFPrimitive
{
	int nVertexData;					// 頂点データのインデックス (GetVertexData で取得)。同じ値の primitive は頂点データを共有している
	unsigned int nVertexCount;			// 以下の 4 つは nVertexData の頂点データと同じもの
	const float* pPositions;
	const float* pNormals;
	const float* pTexCoords;
	unsigned int nIndexCount;
	const unsigned int* pIndices;		// 三角形リスト (strip や fan も三角形リストにしてある)。三角形でなければ NULL
	int nIndexData;						// インデックスデータの番号 (三角形でなければ -1)。同じ indices の accessor を使う primitive は
										// 同じ番号で、pIndices も同じデータを指す (別々のメッシュでも同じ形状だと分かる)
	int nMaterial;						// materials のインデックス (なければ -1)
};

// glTF の mesh
struct MDKglTFMesh
{
	const char* pszName;				// UTF-8 (名前がなければ "")
	unsigned int nPrimitiveCount;
	const MDKglTFPrimitive* pPrimitives;
};

// glTF の node。行列は列優先 (glTF と同じ。OpenGL や glm の mat4 にそのままコピーできる)
// 対応関係 : node.nMesh -> GetMesh のインデックス -> primitive.nMaterial -> GetMaterial のインデックス
struct MDKglTFNode
{
	const char* pszName;				// UTF-8 (名前がなければ "")
	int nParent;						// 親ノードのインデックス (なければ -1)
	unsigned int nChildCount;
	const int* pChildren;				// 子ノードのインデックス (なければ NULL)
	int nMesh;							// メッシュのインデックス (なければ -1)

	// ファイルに TRS で書かれているときの値 (matrix で書かれているときは単位の値)
	float translation[3];
	float rotation[4];					// クォータニオン xyzw
	float scale[3];

	float localMatrix[16];				// 親ノードからの変換
	float worldMatrix[16];				// ルートからの変換 (親のワールド行列 * localMatrix)。
										// MSFT_lod の LOD ノード (とその子孫) は、元のノードの親の下に置いたときの値

	// MSFT_lod : このノード自身が最も詳細な LOD 0 で、pLods が LOD 1, 2, ... のノード (詳細度の高い順)。
	// LOD ノードはシーンの階層には入っていない。元のノードと入れ替えて (同じ親の下で、LOD ノード自身の変換と子で) 描く
	unsigned int nLodCount;
	const int* pLods;					// LOD 1, 2, ... のノードのインデックス (なければ NULL)
	// extras の MSFT_screencoverage : LOD 0, 1, ... を使い始める画面占有率 (大きい順)。
	// 例えば { 0.5, 0.2, 0.01 } なら LOD 0 は 0.5 以上、LOD 1 は 0.2 以上 0.5 未満、LOD 2 は 0.01 以上 0.2 未満で、0.01 未満は描かない
	unsigned int nScreenCoverageCount;
	const float* pScreenCoverages;		// (なければ NULL)
};

class MDKGLTF_API CMDKglTF {
public:
	static CMDKglTF* GetInstance();
	bool LoadglTF(const TCHAR* pszName);

	int GetMaterialCount() const;
	bool GetMaterial(int nIndex, MDKglTFMaterial* pMaterial) const;
	int GetMeshCount() const;
	bool GetMesh(int nIndex, MDKglTFMesh* pMesh) const;
	int GetNodeCount() const;
	bool GetNode(int nIndex, MDKglTFNode* pNode) const;
	int GetRootNodeCount() const;		// 表示するシーンのルートノードの数
	int GetRootNode(int nIndex) const;	// ルートノードのノードインデックス (範囲外なら -1)
	int GetVertexDataCount() const;
	bool GetVertexData(int nIndex, MDKglTFVertexData* pVertexData) const;

private:
	CMDKglTF();
	virtual ~CMDKglTF();
	bool LoadModel(const std::filesystem::path& path);

	struct MDKglTFData;		// 読み込んだデータ (中身は mdkgltf.cpp)
	MDKglTFData* m_pData;
};


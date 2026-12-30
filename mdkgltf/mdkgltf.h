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

#include <memory>

namespace Microsoft { namespace glTF { class IStreamReader; } }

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
	// スキン (JOINTS_0 と WEIGHTS_0。両方があって数が合うときだけ。なければ NULL)。
	// joint の番号は、この頂点を使うノードの skin の pJoints のインデックス
	const unsigned short* pJoints;		// JOINTS_0  : 4 * nVertexCount
	const float* pWeights;				// WEIGHTS_0 : 4 * nVertexCount (正規化された整数で書かれていても float にしてある)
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
	const unsigned short* pJoints;		// nVertexData の頂点データと同じもの
	const float* pWeights;
};

// 画像の形式。pData にミップマップのレベル 0, 1, ... の順に詰めて入れてある
enum MDKglTFImageFormat
{
	MDKGLTF_IMAGE_NONE = 0,				// 読めなかった (対応していない形式など)
	MDKGLTF_IMAGE_RGBA8,				// PNG : 1 画素 4 バイト (RGBA)
	MDKGLTF_IMAGE_BC1,					// DDS (DXT1) : 4x4 画素のブロックごとに 8 バイト
	MDKGLTF_IMAGE_BC2,					// DDS (DXT3) : 4x4 画素のブロックごとに 16 バイト
	MDKGLTF_IMAGE_BC3					// DDS (DXT5) : 4x4 画素のブロックごとに 16 バイト
};

// glTF の image。画素は上の行から順に並んでいる (glTF の UV と同じく、V = 0 が上)
struct MDKglTFImage
{
	const char* pszName;				// UTF-8 (名前がなければ "")
	const char* pszUri;					// UTF-8 (bufferView の画像なら "")
	MDKglTFImageFormat format;
	unsigned int nWidth;				// レベル 0 の大きさ
	unsigned int nHeight;
	unsigned int nMipCount;				// ミップマップのレベルの数 (1 以上。読めなかったら 0)
	unsigned int nDataSize;
	const unsigned char* pData;			// (読めなかったら NULL)
};

// glTF の texture と、その sampler。フィルタとラップは glTF の値 (9728 = NEAREST, 10497 = REPEAT など)。指定がなければ -1
struct MDKglTFTexture
{
	int nImage;							// images のインデックス (なければ -1)
	int nMagFilter;
	int nMinFilter;
	int nWrapS;
	int nWrapT;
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

	// ファイルに TRS で書かれているときの値 (matrix で書かれているときは単位の値。
	// ただし、アニメーションで動かす matrix のノードは、行列を分解した値)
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

	int nSkin;							// skins のインデックス (GetSkin で取得。なければ -1)。nMesh の頂点を、このノードではなく skin の joint で動かす

	// KHR_node_visibility の visible (書かれていなければ true)。false なら、このノードと子孫のメッシュを描かない
	// (子孫が true でも描かない)。MSFT_lod の LOD ノードは、元のノードの子孫として扱う
	bool bVisible;
};

// glTF の skin。頂点の joint の番号 n は pJoints[n] のノードを指す。
// joint 行列 = (メッシュのノードの worldMatrix の逆行列) * (pJoints[n] の worldMatrix) * (pInverseBindMatrices の n 番目)
struct MDKglTFSkin
{
	const char* pszName;				// UTF-8 (名前がなければ "")
	int nSkeleton;						// skeleton のノードのインデックス (なければ -1。描画には使わない)
	unsigned int nJointCount;			// joint の数 (使えない skin は 0)
	const int* pJoints;					// joint のノードのインデックス * nJointCount (なければ NULL)
	const float* pInverseBindMatrices;	// 列優先の 4x4 行列 * nJointCount (ファイルになければ単位行列。なければ NULL)
};

// アニメーションで動かすノードの値 (glTF の animation.channels[].target.path)
enum MDKglTFAnimationPath
{
	MDKGLTF_PATH_TRANSLATION = 0,		// xyz
	MDKGLTF_PATH_ROTATION,				// クォータニオン xyzw
	MDKGLTF_PATH_SCALE,					// xyz
	MDKGLTF_PATH_WEIGHTS				// モーフターゲットの重み (ターゲットの数だけ)
};

// キーフレームの間の補間 (glTF の animation.samplers[].interpolation)
enum MDKglTFInterpolation
{
	MDKGLTF_INTERPOLATION_LINEAR = 0,	// 線形 (回転は球面線形補間)
	MDKGLTF_INTERPOLATION_STEP,			// 次のキーフレームまで前の値のまま
	MDKGLTF_INTERPOLATION_CUBICSPLINE	// エルミート曲線 (キーフレームごとに入りの接線、値、出の接線を持つ)
};

// glTF の animation.samplers の 1 つ。キーフレームの時刻と値
struct MDKglTFAnimationSampler
{
	MDKglTFInterpolation interpolation;
	unsigned int nKeyCount;				// キーフレームの数 (読めなかったら 0)
	const float* pTimes;				// 時刻 (秒、昇順) * nKeyCount
	unsigned int nComponentCount;		// 1 つの値の float の数 (translation と scale は 3、rotation は 4、weights はターゲットの数)
	const float* pValues;				// 値 * nKeyCount。CUBICSPLINE ではキーフレームごとに 入りの接線, 値, 出の接線 の順で 3 倍の数がある
										// (正規化された整数で書かれていても float にしてある)
};

// glTF の animation.channels の 1 つ。サンプラーの値でノードの translation, rotation, scale, weights のどれかを動かす。
// 使えない channel (ノードやサンプラーがない、値の数が合わない、など) は入れていない
struct MDKglTFAnimationChannel
{
	int nSampler;						// MDKglTFAnimation の pSamplers のインデックス
	int nNode;							// 動かすノードのインデックス
	MDKglTFAnimationPath path;
};

// glTF の animation
struct MDKglTFAnimation
{
	const char* pszName;				// UTF-8 (名前がなければ "")
	float startTime;					// channel が使うサンプラーの最初と最後のキーフレームの時刻 (秒)。channel がなければ 0
	float endTime;
	unsigned int nChannelCount;
	const MDKglTFAnimationChannel* pChannels;	// (なければ NULL)
	unsigned int nSamplerCount;			// glTF の samplers と同じ数、同じ順番
	const MDKglTFAnimationSampler* pSamplers;	// (なければ NULL)
};

class MDKGLTF_API CMDKglTF {
public:
	static CMDKglTF* GetInstance();

	// 複数のモデルを持てる。読み込みに成功するたびにモデルを追加し (番号は 0, 1, ... の順)、それを選んだ状態にする。
	// 読めなかったときは何も追加せず、選んでいたモデルもそのまま。
	// 下の Get... と ApplyAnimation は、選んでいるモデルのデータを使う
	bool LoadglTF(const TCHAR* pszName);
	// mdkgltf.dll のリソース (種類 "GLTF"、名前はファイル名) から読む。
	// glTF の中の uri (.bin や画像) も同じ種類のリソースから、uri を名前として探す
	bool LoadglTFResource(const TCHAR* pszName);
	int GetModelCount() const;
	bool SelectModel(int nModel);		// 範囲外なら false (選んでいるモデルは変わらない)
	int GetSelectedModel() const;		// モデルがなければ -1
	void Clear();						// 全モデルを捨てる (ポインタで返したデータも無効になる)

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
	int GetTextureCount() const;
	bool GetTexture(int nIndex, MDKglTFTexture* pTexture) const;
	int GetImageCount() const;
	bool GetImage(int nIndex, MDKglTFImage* pImage) const;
	int GetSkinCount() const;
	bool GetSkin(int nIndex, MDKglTFSkin* pSkin) const;
	int GetAnimationCount() const;
	bool GetAnimation(int nIndex, MDKglTFAnimation* pAnimation) const;
	// アニメーション nAnimation の時刻 fTime (秒) の値を、動かすノードの translation, rotation, scale に入れ、
	// そのノードと子孫 (MSFT_lod の LOD ノードも) の localMatrix と worldMatrix を計算し直す。
	// 最初のキーフレームより前は最初の値、最後より後は最後の値になる (繰り返しは呼び出し側で時刻を決める)。
	// 前に別のアニメーションを適用していたら、そのアニメーションが動かしたノードをファイルの値に戻してから適用する。
	// matrix で書かれたノードも、読み込み時に行列を TRS に分解してあるので動かす。weights (モーフ) は動かさない
	bool ApplyAnimation(int nAnimation, float fTime);

private:
	CMDKglTF();
	virtual ~CMDKglTF();
	bool LoadModel(std::unique_ptr<Microsoft::glTF::IStreamReader> streamReader, const std::filesystem::path& pathFile);

	struct MDKglTFData;		// 読み込んだデータ (中身は mdkgltf.cpp)
	struct ModelList;		// 読み込んだ全モデル (中身は mdkgltf.cpp)
	ModelList* m_pModels;
	MDKglTFData* m_pData;	// 選んでいるモデル (m_pModels の 1 つ。なければ NULL)
	int m_nSelected;
};


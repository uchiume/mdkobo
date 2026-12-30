#include "pch.h"
#include "framework.h"
#include <GLTFSDK/GLTF.h>
#include <GLTFSDK/GLTFResourceReader.h>
#include <GLTFSDK/GLBResourceReader.h>
#include <GLTFSDK/Deserialize.h>
#include <GLTFSDK/MeshPrimitiveUtils.h>
#include <GLTFSDK/AnimationUtils.h>
#include <GLTFSDK/RapidJsonUtils.h>

// KHR_draco_mesh_compression の展開 (Google Draco)。
// Draco のソースには CP932 で表せない文字があるので、その警告 (C4819) だけを抑える
#pragma warning(push)
#pragma warning(disable : 4819)
#include <draco/compression/decode.h>
#pragma warning(pop)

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

#include <fstream>
#include <sstream>
#include <iostream>

#include <algorithm>
#include <cmath>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "mdkgltf.h"
#include "lodepng.h"

extern HMODULE g_hModule;   // mdkgltf.dll (LoadglTFResource で読むリソースはこの DLL にある)

using namespace Microsoft::glTF;

// ファイル全体をメモリマップして読むstreambuf。
// glTF-SDKはインターリーブされた頂点を1頂点ずつseekして読むため、ifstreamではseekのたびに
// バッファが捨てられて非常に遅くなる (122k プリミティブのデータで約5分)。マップならseekはポインタの移動だけで済む
class MappedFileStreamBuf : public std::streambuf
{
public:
    MappedFileStreamBuf() = default;
    MappedFileStreamBuf(const MappedFileStreamBuf&) = delete;
    MappedFileStreamBuf& operator=(const MappedFileStreamBuf&) = delete;

    ~MappedFileStreamBuf()
    {
        if (m_view) UnmapViewOfFile(m_view);
        if (m_mapping) CloseHandle(m_mapping);
        if (m_file != INVALID_HANDLE_VALUE) CloseHandle(m_file);
    }

    // 開けなければ (サイズ0のファイルなど) falseを返す
    bool Open(const fs::path& path)
    {
        m_file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (m_file == INVALID_HANDLE_VALUE) return false;
        LARGE_INTEGER size = {};
        if (!GetFileSizeEx(m_file, &size) || size.QuadPart <= 0) return false;
        m_mapping = CreateFileMappingW(m_file, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!m_mapping) return false;
        m_view = MapViewOfFile(m_mapping, FILE_MAP_READ, 0, 0, 0);
        if (!m_view) return false;
        m_begin = static_cast<char*>(m_view);
        m_size = size.QuadPart;
        SetWindow(0);
        return true;
    }

protected:
    int_type underflow() override
    {
        const off_type pos = egptr() - m_begin;
        if (pos >= m_size) return traits_type::eof();
        SetWindow(pos);
        return traits_type::to_int_type(*gptr());
    }

    pos_type seekoff(off_type off, std::ios_base::seekdir dir, std::ios_base::openmode which) override
    {
        if (!(which & std::ios_base::in)) return pos_type(off_type(-1));
        const off_type now = gptr() - m_begin;
        const off_type target = dir == std::ios_base::beg ? off : dir == std::ios_base::cur ? now + off : m_size + off;
        if (target < 0 || target > m_size) return pos_type(off_type(-1));
        SetWindow(target);
        return pos_type(target);
    }

    pos_type seekpos(pos_type pos, std::ios_base::openmode which) override
    {
        return seekoff(off_type(pos), std::ios_base::beg, which);
    }

private:
    // MSVCのstreambufは取得領域の残りをintで持つので、2GBを超える範囲を一度にsetgできない。
    // posから最大1GBを取得領域にし、読み進めたらunderflowで次の範囲に移る
    void SetWindow(off_type pos)
    {
        const off_type window = (std::min<off_type>)(m_size - pos, off_type(1) << 30);
        setg(m_begin + pos, m_begin + pos, m_begin + pos + window);
    }

    char* m_begin = nullptr;
    off_type m_size = 0;
    HANDLE m_file = INVALID_HANDLE_VALUE;
    HANDLE m_mapping = nullptr;
    void* m_view = nullptr;
};

class MappedFileStream : public std::istream
{
public:
    MappedFileStream() : std::istream(nullptr) {}
    bool Open(const fs::path& path)
    {
        if (!m_buf.Open(path)) return false;
        rdbuf(&m_buf);  // 状態もgoodに戻る
        return true;
    }
private:
    MappedFileStreamBuf m_buf;
};

// The glTF SDK is decoupled from all file I/O by the IStreamReader (and IStreamWriter)
// interface(s) and the C++ stream-based I/O library. This allows the glTF SDK to be used in
// sandboxed environments, such as WebAssembly modules and UWP apps, where any file I/O code
// must be platform or use-case specific.
class StreamReader : public IStreamReader
{
public:
    StreamReader(fs::path pathBase) : m_pathBase(std::move(pathBase))
    {
        assert(m_pathBase.has_root_path());
    }

    // Resolves the relative URIs of any external resources declared in the glTF manifest
    std::shared_ptr<std::istream> GetInputStream(const std::string& filename) const override
    {
        // In order to construct a valid stream:
        // 1. The filename argument will be encoded as UTF-8 so use filesystem::u8path to
        //    correctly construct a path instance.
        // 2. Generate an absolute path by concatenating m_pathBase with the specified filename
        //    path. The filesystem::operator/ uses the platform's preferred directory separator
        //    if appropriate.
        // 3. Always open the file stream in binary mode. The glTF SDK will handle any text
        //    encoding issues for us.
        auto streamPath = m_pathBase / fs::u8path(filename);
        auto mapped = std::make_shared<MappedFileStream>();
        if (mapped->Open(streamPath))
        {
            return mapped;
        }

        // メモリマップできないときは普通に開く
        auto stream = std::make_shared<std::ifstream>(streamPath, std::ios_base::binary);

        // Check if the stream has no errors and is ready for I/O operations
        if (!stream || !(*stream))
        {
            throw std::runtime_error("Unable to create a valid input stream for uri: " + filename);
        }

        return stream;
    }

private:
    fs::path m_pathBase;
};

// DLL のリソースから読む。種類は "GLTF"、名前は glTF のファイル名や uri (大文字と小文字は区別しない)
class ResourceStreamReader : public IStreamReader
{
public:
    ResourceStreamReader(HMODULE hModule) : m_hModule(hModule)
    {
    }

    std::shared_ptr<std::istream> GetInputStream(const std::string& filename) const override
    {
        std::wstring name;
        int nLength = ::MultiByteToWideChar(CP_UTF8, 0, filename.c_str(), (int)filename.size(), NULL, 0);
        if (nLength > 0)
        {
            name.resize(nLength);
            ::MultiByteToWideChar(CP_UTF8, 0, filename.c_str(), (int)filename.size(), &name[0], nLength);
        }

        HRSRC hRes = name.empty() ? NULL : ::FindResourceW(m_hModule, name.c_str(), L"GLTF");
        HGLOBAL hMem = (hRes != NULL) ? ::LoadResource(m_hModule, hRes) : NULL;
        const char* pMem = (hMem != NULL) ? (const char*)::LockResource(hMem) : NULL;
        if (pMem == NULL)
        {
            throw std::runtime_error("Unable to find the resource for uri: " + filename);
        }

        DWORD dwSize = ::SizeofResource(m_hModule, hRes);
        return std::make_shared<std::istringstream>(std::string(pMem, dwSize), std::ios_base::in | std::ios_base::binary);
    }

private:
    HMODULE m_hModule;
};

// 読み込んだ glTF のデータ。ポインタを返すので、読み込み後は配列のサイズを変えないこと
struct CMDKglTF::MDKglTFData
{
    struct Material
    {
        std::string name;
        MDKglTFMaterial material;
    };

    // 頂点データ。同じ accessor の組み合わせは 1 回だけ読む
    struct VertexData
    {
        std::vector<float> positions;
        std::vector<float> normals;
        std::vector<float> texCoords;
        std::vector<unsigned short> joints;     // JOINTS_0 (4 * 頂点数。なければ空)
        std::vector<float> weights;             // WEIGHTS_0 (4 * 頂点数。なければ空)
        MDKglTFVertexData view;                 // 呼び出し側に返す形
    };

    struct Primitive
    {
        int nVertexData;
        int nIndexData;                         // indexData のインデックス (三角形でなければ -1)
        int nMaterial;
    };

    struct Mesh
    {
        std::string name;
        std::vector<Primitive> primitives;
        std::vector<MDKglTFPrimitive> views;    // primitives を指す、呼び出し側に返す形
    };

    std::vector<Material> materials;
    std::vector<VertexData> vertexData;
    std::vector<std::vector<unsigned int>> indexData;   // 三角形リストのインデックス。同じ accessor は 1 回だけ読む
    std::vector<Mesh> meshes;

    struct Node
    {
        std::string name;
        std::vector<int> children;
        std::vector<int> lods;                  // MSFT_lod の ids (LOD 1, 2, ...)
        std::vector<float> screenCoverages;     // extras の MSFT_screencoverage
        bool bMatrix;                           // matrix で書かれていて、localMatrix はファイルの行列のまま
                                                // (アニメーションで動かすノードは、読み込み時に TRS に分解して false にする)
        float restTranslation[3];               // ファイルの TRS (アニメーションを止めたときに戻す値)
        float restRotation[4];
        float restScale[3];
        MDKglTFNode view;                       // 呼び出し側に返す形
    };

    std::vector<Node> nodes;
    std::vector<int> rootNodes;                 // シーンのルートノード

    struct Skin
    {
        std::string name;
        std::vector<int> joints;                // joint のノードのインデックス (使えない skin は空)
        std::vector<float> inverseBindMatrices; // 16 * joint の数
        MDKglTFSkin view;                       // 呼び出し側に返す形
    };

    std::vector<Skin> skins;

    struct Image
    {
        std::string name;
        std::string uri;
        std::vector<unsigned char> pixels;      // ミップマップのレベル 0, 1, ... (読めなかったら空)
        MDKglTFImage view;                      // 呼び出し側に返す形
    };

    std::vector<MDKglTFTexture> textures;
    std::vector<Image> images;

    struct AnimationSampler
    {
        std::vector<float> times;
        std::vector<float> values;
    };

    struct Animation
    {
        std::string name;
        std::vector<AnimationSampler> samplers; // glTF の samplers と同じ順番
        std::vector<MDKglTFAnimationSampler> samplerViews;  // samplers を指す、呼び出し側に返す形
        std::vector<MDKglTFAnimationChannel> channels;
        MDKglTFAnimation view;                  // 呼び出し側に返す形
    };

    std::vector<Animation> animations;
    int nAppliedAnimation = -1;                 // 最後に ApplyAnimation で適用したアニメーション (なければ -1)

    // 読み込み (LoadModel からこの順番で呼ぶ)
    void ReadMaterials(const Document& document);
    void ReadMeshes(const Document& document, const GLTFResourceReader& reader);
    // ReadMeshes が使う
    struct PrimitiveCache;
    bool ReadDracoPrimitive(const Document& document, const GLTFResourceReader& reader, const MeshPrimitive& primitive,
        PrimitiveCache& cache, Primitive& data);
    void ReadAccessorPrimitive(const Document& document, const GLTFResourceReader& reader, const MeshPrimitive& primitive,
        PrimitiveCache& cache, Primitive& data);
    void SetMeshViews();

    void ReadNodes(const Document& document);
    void ReadRootNodes(const Document& document);
    void ReadSkins(const Document& document, const GLTFResourceReader& reader);
    void ComputeWorldMatrices();
    void ReadAnimations(const Document& document, const GLTFResourceReader& reader);
    void ReadTextures(const Document& document);
    void ReadImages(const Document& document, const GLTFResourceReader& reader);

    // アニメーションの再生 (ApplyAnimation から呼ぶ)
    void ResetAnimatedNodes(int nAnimation);
    void UpdateWorldMatrices(const std::vector<int>& changed);
};

namespace
{
    // JSON の文字列から "key" : [ 数値, ... ] の配列を読む。
    // glTF SDK は知らない拡張と extras を JSON の文字列のまま持っているので、
    // MSFT_lod の ids と extras の MSFT_screencoverage だけを簡単に読み取る
    bool ReadNumberArray(const std::string& json, const char* pszKey, std::vector<double>& values)
    {
        values.clear();
        std::string quoted = std::string("\"") + pszKey + "\"";
        size_t pos = json.find(quoted);
        if (pos == std::string::npos)
        {
            return false;
        }
        pos = json.find_first_not_of(" \t\r\n", pos + quoted.size());
        if (pos == std::string::npos || json[pos] != ':')
        {
            return false;
        }
        pos = json.find_first_not_of(" \t\r\n", pos + 1);
        if (pos == std::string::npos || json[pos] != '[')
        {
            return false;
        }
        pos++;
        for (;;)
        {
            pos = json.find_first_not_of(" \t\r\n,", pos);
            if (pos == std::string::npos)
            {
                return false;
            }
            if (json[pos] == ']')
            {
                return true;
            }
            const char* pStart = json.c_str() + pos;
            char* pEnd = NULL;
            double value = strtod(pStart, &pEnd);
            if (pEnd == pStart)
            {
                return false;
            }
            values.push_back(value);
            pos += (size_t)(pEnd - pStart);
        }
    }

    // JSON の文字列から "key" : true / false を読む (KHR_node_visibility の visible)
    bool ReadBool(const std::string& json, const char* pszKey, bool* pbValue)
    {
        std::string quoted = std::string("\"") + pszKey + "\"";
        size_t pos = json.find(quoted);
        if (pos == std::string::npos)
        {
            return false;
        }
        pos = json.find_first_not_of(" \t\r\n", pos + quoted.size());
        if (pos == std::string::npos || json[pos] != ':')
        {
            return false;
        }
        pos = json.find_first_not_of(" \t\r\n", pos + 1);
        if (pos != std::string::npos && json.compare(pos, 4, "true") == 0)
        {
            *pbValue = true;
            return true;
        }
        if (pos != std::string::npos && json.compare(pos, 5, "false") == 0)
        {
            *pbValue = false;
            return true;
        }
        return false;
    }

    // KHR_draco_mesh_compression の内容
    struct DracoPrimitive
    {
        std::string bufferViewId;               // 圧縮したデータの bufferView
        std::map<std::string, int> attributes;  // 属性名 (POSITION など) -> Draco の属性 ID
    };

    const char* const KHR_DRACO_MESH_COMPRESSION = "KHR_draco_mesh_compression";

    // primitive が KHR_draco_mesh_compression を持っていれば内容を読む
    bool GetDracoPrimitive(const Document& document, const MeshPrimitive& primitive, DracoPrimitive& draco)
    {
        auto it = primitive.extensions.find(KHR_DRACO_MESH_COMPRESSION);
        if (it == primitive.extensions.end())
        {
            return false;
        }

        auto json = RapidJsonUtils::CreateDocumentFromString(it->second);
        if (!json.IsObject() || !json.HasMember("bufferView") || !json["bufferView"].IsUint()
            || !json.HasMember("attributes") || !json["attributes"].IsObject())
        {
            throw GLTFException("Invalid KHR_draco_mesh_compression");
        }
        const size_t nBufferView = json["bufferView"].GetUint();
        if (nBufferView >= document.bufferViews.Size())
        {
            throw GLTFException("KHR_draco_mesh_compression: bufferView is out of range");
        }

        draco.bufferViewId = document.bufferViews[nBufferView].id;
        draco.attributes.clear();
        // GetObject() は Windows のマクロ (GetObjectW) と衝突するので、MemberBegin/MemberEnd で回す
        const auto& attributes = json["attributes"];
        for (auto it = attributes.MemberBegin(); it != attributes.MemberEnd(); ++it)
        {
            if (it->value.IsInt())
            {
                draco.attributes[it->name.GetString()] = it->value.GetInt();
            }
        }
        return true;
    }

    // Draco の属性を T (float なら正規化された整数は 0～1 / -1～1 になる) の配列にする。
    // Draco に含まれない属性は空のままにする
    template<typename T>
    void ReadDracoAttribute(const draco::Mesh& mesh, const DracoPrimitive& draco, const char* pszName, int nComponents, std::vector<T>& values)
    {
        values.clear();
        auto it = draco.attributes.find(pszName);
        if (it == draco.attributes.end())
        {
            return;
        }

        const draco::PointAttribute* pAttribute = mesh.GetAttributeByUniqueId((uint32_t)it->second);
        if (pAttribute == NULL || pAttribute->num_components() != nComponents)
        {
            throw GLTFException(std::string("KHR_draco_mesh_compression: invalid attribute ") + pszName);
        }

        values.resize((size_t)mesh.num_points() * nComponents);
        for (draco::PointIndex i(0); i < mesh.num_points(); ++i)
        {
            if (!pAttribute->ConvertValue<T>(pAttribute->mapped_index(i), (int8_t)nComponents, &values[(size_t)i.value() * nComponents]))
            {
                throw GLTFException(std::string("KHR_draco_mesh_compression: cannot convert attribute ") + pszName);
            }
        }
    }

    // KHR_draco_mesh_compression の bufferView を展開して、頂点 (POSITION, NORMAL, TEXCOORD_0, JOINTS_0, WEIGHTS_0) と
    // 三角形リストのインデックスを取り出す。
    // 頂点の順番は Draco が決めるので、元の accessor の順番とは限らない (インデックスはこの頂点を指す)
    void DecodeDracoPrimitive(const Document& document, const GLTFResourceReader& reader, const DracoPrimitive& draco,
        std::vector<float>& positions, std::vector<float>& normals, std::vector<float>& texCoords,
        std::vector<unsigned short>& joints, std::vector<float>& weights, std::vector<unsigned int>& indices)
    {
        std::vector<uint8_t> data = reader.ReadBinaryData<uint8_t>(document, document.bufferViews.Get(draco.bufferViewId));

        draco::DecoderBuffer buffer;
        buffer.Init(reinterpret_cast<const char*>(data.data()), data.size());
        draco::Decoder decoder;
        auto result = decoder.DecodeMeshFromBuffer(&buffer);
        if (!result.ok())
        {
            throw GLTFException("KHR_draco_mesh_compression: " + result.status().error_msg_string());
        }
        std::unique_ptr<draco::Mesh> mesh = std::move(result).value();

        ReadDracoAttribute(*mesh, draco, ACCESSOR_POSITION, 3, positions);
        if (positions.empty())
        {
            throw GLTFException("KHR_draco_mesh_compression: no POSITION");
        }
        ReadDracoAttribute(*mesh, draco, ACCESSOR_NORMAL, 3, normals);
        ReadDracoAttribute(*mesh, draco, ACCESSOR_TEXCOORD_0, 2, texCoords);
        ReadDracoAttribute(*mesh, draco, ACCESSOR_JOINTS_0, 4, joints);
        ReadDracoAttribute(*mesh, draco, ACCESSOR_WEIGHTS_0, 4, weights);

        // 点群なら面がないので、インデックスは空になる
        indices.resize((size_t)mesh->num_faces() * 3);
        for (draco::FaceIndex f(0); f < mesh->num_faces(); ++f)
        {
            const draco::Mesh::Face& face = mesh->face(f);
            for (int k = 0; k < 3; k++)
            {
                indices[(size_t)f.value() * 3 + k] = face[k].value();
            }
        }
    }

    // glTF の ID (文字列) をインデックスにする。空なら -1
    template<typename T>
    int GetIndexFromId(const T& container, const std::string& id)
    {
        if (id.empty() || !container.Has(id))
        {
            return -1;
        }
        return (int)container.GetIndex(id);
    }

    // JOINTS_0 を読む (unsigned byte か unsigned short の VEC4)。読めなければ空にする
    std::vector<unsigned short> ReadJoints(const Document& document, const GLTFResourceReader& reader, const Accessor& accessor)
    {
        std::vector<unsigned short> joints;
        if (accessor.type != TYPE_VEC4)
        {
            return joints;
        }
        try
        {
            if (accessor.componentType == COMPONENT_UNSIGNED_BYTE)
            {
                std::vector<uint8_t> values = reader.ReadBinaryData<uint8_t>(document, accessor);
                joints.assign(values.begin(), values.end());
            }
            else if (accessor.componentType == COMPONENT_UNSIGNED_SHORT)
            {
                std::vector<uint16_t> values = reader.ReadBinaryData<uint16_t>(document, accessor);
                joints.assign(values.begin(), values.end());
            }
        } catch (const GLTFException&) {
            joints.clear();
        }
        return joints;
    }

    // WEIGHTS_0 を読む (float か、正規化された unsigned byte / unsigned short の VEC4)。読めなければ空にする
    std::vector<float> ReadWeights(const Document& document, const GLTFResourceReader& reader, const Accessor& accessor)
    {
        std::vector<float> weights;
        if (accessor.type != TYPE_VEC4)
        {
            return weights;
        }
        try
        {
            weights = reader.ReadFloatData(document, accessor);
        } catch (const GLTFException&) {
            weights.clear();
        }
        return weights;
    }

    // glTF の animation の path。知らないものは false
    bool ConvertAnimationPath(TargetPath path, MDKglTFAnimationPath& result)
    {
        switch (path)
        {
        case TARGET_TRANSLATION:
            result = MDKGLTF_PATH_TRANSLATION;
            return true;
        case TARGET_ROTATION:
            result = MDKGLTF_PATH_ROTATION;
            return true;
        case TARGET_SCALE:
            result = MDKGLTF_PATH_SCALE;
            return true;
        case TARGET_WEIGHTS:
            result = MDKGLTF_PATH_WEIGHTS;
            return true;
        default:
            return false;
        }
    }

    // animation.samplers の 1 つを読む。読めなければ (accessor が不正など) nKeyCount を 0 にする
    void ReadAnimationSampler(const Document& document, const GLTFResourceReader& reader, const AnimationSampler& src,
        std::vector<float>& times, std::vector<float>& values, MDKglTFAnimationSampler& view)
    {
        switch (src.interpolation)
        {
        case INTERPOLATION_STEP:
            view.interpolation = MDKGLTF_INTERPOLATION_STEP;
            break;
        case INTERPOLATION_CUBICSPLINE:
            view.interpolation = MDKGLTF_INTERPOLATION_CUBICSPLINE;
            break;
        default:
            view.interpolation = MDKGLTF_INTERPOLATION_LINEAR;   // 既定値
            break;
        }
        view.nKeyCount = 0;
        view.nComponentCount = 0;
        view.pTimes = NULL;
        view.pValues = NULL;

        try
        {
            // 時刻は float のスカラー。値は正規化された整数でもよい (KHR_mesh_quantization) ので float にして読む
            times = AnimationUtils::GetKeyframeTimes(document, reader, src);
            values = reader.ReadFloatData(document, document.accessors.Get(src.outputAccessorId));
        } catch (const std::exception&) {
            times.clear();
            values.clear();
            return;
        }

        // 値の数は キーフレームの数 * 成分の数 (CUBICSPLINE はその 3 倍)。時刻は昇順でなければならない
        const size_t nPerKey = (view.interpolation == MDKGLTF_INTERPOLATION_CUBICSPLINE) ? 3 : 1;
        bool bValid = !times.empty() && !values.empty() && values.size() % (times.size() * nPerKey) == 0;
        for (size_t k = 1; bValid && k < times.size(); k++)
        {
            bValid = times[k - 1] < times[k];
        }
        if (!bValid)
        {
            times.clear();
            values.clear();
            return;
        }
        view.nKeyCount = (unsigned int)times.size();
        view.nComponentCount = (unsigned int)(values.size() / (times.size() * nPerKey));
    }

    // クォータニオン (xyzw) を正規化する。長さ 0 なら回転なしにする
    void NormalizeQuaternion(float q[4])
    {
        float len = sqrtf(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (len <= 0.0f)
        {
            q[0] = q[1] = q[2] = 0.0f;
            q[3] = 1.0f;
            return;
        }
        for (int i = 0; i < 4; i++)
        {
            q[i] /= len;
        }
    }

    // 球面線形補間 (glTF の LINEAR の回転)。短い方の向きに回る
    void Slerp(const float a[4], const float b[4], float t, float out[4])
    {
        float d = a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3];
        float sign = 1.0f;
        if (d < 0.0f)
        {
            d = -d;
            sign = -1.0f;
        }
        float wa = 1.0f - t;
        float wb = t;
        if (d < 0.9995f)
        {
            // ほぼ同じ向きでなければ球面上で補間する (同じ向きに近いときは線形補間して正規化する)
            float theta = acosf(d);
            float s = sinf(theta);
            wa = sinf((1.0f - t) * theta) / s;
            wb = sinf(t * theta) / s;
        }
        for (int i = 0; i < 4; i++)
        {
            out[i] = wa * a[i] + wb * sign * b[i];
        }
        NormalizeQuaternion(out);
    }

    // サンプラーの時刻 t の値を out (nComponentCount 個) に入れる。bRotation なら回転 (クォータニオン) として補間する
    void SampleAnimation(const MDKglTFAnimationSampler& sampler, float t, bool bRotation, float* out)
    {
        const unsigned int n = sampler.nComponentCount;
        const bool bCubic = sampler.interpolation == MDKGLTF_INTERPOLATION_CUBICSPLINE;
        // キーフレーム k の値 (CUBICSPLINE は 入りの接線, 値, 出の接線 の順に並んでいる)
        auto value = [&](unsigned int k) { return sampler.pValues + (bCubic ? (k * 3 + 1) * n : k * n); };

        const unsigned int nLast = sampler.nKeyCount - 1;
        if (t <= sampler.pTimes[0] || nLast == 0)
        {
            memcpy(out, value(0), sizeof(float) * n);
        }
        else if (t >= sampler.pTimes[nLast])
        {
            memcpy(out, value(nLast), sizeof(float) * n);
        }
        else
        {
            // t を含む区間 [k, k + 1]
            unsigned int k = (unsigned int)(std::upper_bound(sampler.pTimes, sampler.pTimes + sampler.nKeyCount, t) - sampler.pTimes) - 1;
            const float t0 = sampler.pTimes[k];
            const float dt = sampler.pTimes[k + 1] - t0;
            const float u = (t - t0) / dt;
            const float* v0 = value(k);
            const float* v1 = value(k + 1);
            switch (sampler.interpolation)
            {
            case MDKGLTF_INTERPOLATION_STEP:
                memcpy(out, v0, sizeof(float) * n);
                break;
            case MDKGLTF_INTERPOLATION_CUBICSPLINE:
            {
                // エルミート曲線。接線には区間の長さを掛ける (glTF 仕様の付録 C)
                const float* outTangent0 = v0 + n;
                const float* inTangent1 = v1 - n;
                const float u2 = u * u;
                const float u3 = u2 * u;
                const float h00 = 2.0f * u3 - 3.0f * u2 + 1.0f;
                const float h10 = u3 - 2.0f * u2 + u;
                const float h01 = -2.0f * u3 + 3.0f * u2;
                const float h11 = u3 - u2;
                for (unsigned int i = 0; i < n; i++)
                {
                    out[i] = h00 * v0[i] + h10 * dt * outTangent0[i] + h01 * v1[i] + h11 * dt * inTangent1[i];
                }
                break;
            }
            default:
                if (bRotation && n == 4)
                {
                    Slerp(v0, v1, u, out);
                    return;
                }
                for (unsigned int i = 0; i < n; i++)
                {
                    out[i] = v0[i] + (v1[i] - v0[i]) * u;
                }
                break;
            }
        }
        if (bRotation && n == 4)
        {
            NormalizeQuaternion(out);
        }
    }

    // 行列はすべて列優先 (glTF と同じ)。m[列 * 4 + 行]
    void SetIdentity(float m[16])
    {
        for (int i = 0; i < 16; i++)
        {
            m[i] = (i % 5 == 0) ? 1.0f : 0.0f;
        }
    }

    // out = a * b
    void MultiplyMatrix(const float a[16], const float b[16], float out[16])
    {
        float r[16];
        for (int col = 0; col < 4; col++)
        {
            for (int row = 0; row < 4; row++)
            {
                float sum = 0.0f;
                for (int k = 0; k < 4; k++)
                {
                    sum += a[k * 4 + row] * b[col * 4 + k];
                }
                r[col * 4 + row] = sum;
            }
        }
        memcpy(out, r, sizeof(r));
    }

    // T * R * S
    void MakeMatrixFromTRS(const float t[3], const float q[4], const float s[3], float m[16])
    {
        float x = q[0], y = q[1], z = q[2], w = q[3];
        float r[9] = {
            1.0f - 2.0f * (y * y + z * z), 2.0f * (x * y + z * w),        2.0f * (x * z - y * w),         // 1 列目
            2.0f * (x * y - z * w),        1.0f - 2.0f * (x * x + z * z), 2.0f * (y * z + x * w),         // 2 列目
            2.0f * (x * z + y * w),        2.0f * (y * z - x * w),        1.0f - 2.0f * (x * x + y * y)   // 3 列目
        };
        for (int col = 0; col < 3; col++)
        {
            for (int row = 0; row < 3; row++)
            {
                m[col * 4 + row] = r[col * 3 + row] * s[col];
            }
            m[col * 4 + 3] = 0.0f;
        }
        m[12] = t[0];
        m[13] = t[1];
        m[14] = t[2];
        m[15] = 1.0f;
    }

    // 列優先の行列を translation, rotation (クォータニオン xyzw), scale に分解する。
    // 鏡映 (行列式が負) は x の scale を負にして表す。せん断は表せないので無くなる
    void DecomposeMatrix(const float m[16], float t[3], float q[4], float s[3])
    {
        t[0] = m[12];
        t[1] = m[13];
        t[2] = m[14];

        // scale は各列の長さ
        float r[9];
        for (int col = 0; col < 3; col++)
        {
            const float* c = m + col * 4;
            s[col] = sqrtf(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        }
        float det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
        if (det < 0.0f)
        {
            s[0] = -s[0];
        }
        for (int col = 0; col < 3; col++)
        {
            for (int row = 0; row < 3; row++)
            {
                r[col * 3 + row] = (s[col] != 0.0f) ? m[col * 4 + row] / s[col] : ((row == col) ? 1.0f : 0.0f);
            }
        }

        // 回転行列からクォータニオン。r[列 * 3 + 行] なので R(行, 列) = r[列 * 3 + 行]。
        // 対角成分の大きいものを使って、0 に近い値での割り算を避ける
        auto R = [&r](int row, int col) { return r[col * 3 + row]; };
        float trace = R(0, 0) + R(1, 1) + R(2, 2);
        if (trace > 0.0f)
        {
            float k = sqrtf(trace + 1.0f) * 2.0f;	// 4w
            q[3] = 0.25f * k;
            q[0] = (R(2, 1) - R(1, 2)) / k;
            q[1] = (R(0, 2) - R(2, 0)) / k;
            q[2] = (R(1, 0) - R(0, 1)) / k;
        }
        else if (R(0, 0) > R(1, 1) && R(0, 0) > R(2, 2))
        {
            float k = sqrtf(1.0f + R(0, 0) - R(1, 1) - R(2, 2)) * 2.0f;	// 4x
            q[3] = (R(2, 1) - R(1, 2)) / k;
            q[0] = 0.25f * k;
            q[1] = (R(0, 1) + R(1, 0)) / k;
            q[2] = (R(0, 2) + R(2, 0)) / k;
        }
        else if (R(1, 1) > R(2, 2))
        {
            float k = sqrtf(1.0f + R(1, 1) - R(0, 0) - R(2, 2)) * 2.0f;	// 4y
            q[3] = (R(0, 2) - R(2, 0)) / k;
            q[0] = (R(0, 1) + R(1, 0)) / k;
            q[1] = 0.25f * k;
            q[2] = (R(1, 2) + R(2, 1)) / k;
        }
        else
        {
            float k = sqrtf(1.0f + R(2, 2) - R(0, 0) - R(1, 1)) * 2.0f;	// 4z
            q[3] = (R(1, 0) - R(0, 1)) / k;
            q[0] = (R(0, 2) + R(2, 0)) / k;
            q[1] = (R(1, 2) + R(2, 1)) / k;
            q[2] = 0.25f * k;
        }
        NormalizeQuaternion(q);
    }

    // 画像を読んだ結果
    struct DecodedImage
    {
        MDKglTFImageFormat format = MDKGLTF_IMAGE_NONE;
        unsigned int nWidth = 0;
        unsigned int nHeight = 0;
        unsigned int nMipCount = 0;
        std::vector<unsigned char> pixels;
    };

    // PNG を RGBA (1 画素 4 バイト) にする (LodePNG)
    bool DecodePNG(const std::vector<uint8_t>& src, DecodedImage& dst)
    {
        unsigned int nWidth = 0, nHeight = 0;
        if (lodepng::decode(dst.pixels, nWidth, nHeight, src.data(), src.size(), LCT_RGBA, 8) != 0 || nWidth == 0 || nHeight == 0)
        {
            dst.pixels.clear();
            return false;
        }
        dst.format = MDKGLTF_IMAGE_RGBA8;
        dst.nWidth = nWidth;
        dst.nHeight = nHeight;
        dst.nMipCount = 1;
        return true;
    }

    // DDS (DXT1, DXT3, DXT5) の圧縮されたブロックとミップマップをそのまま取り出す。
    // http://www.opengl-tutorial.org/beginners-tutorials/tutorial-5-a-textured-cube/ の loadDDS と同じ読み方。
    // DDS は上の行から並んでいて glTF の UV (V = 0 が上) と同じ向きなので、V を反転しなくてよい
    bool DecodeDDS(const std::vector<uint8_t>& src, DecodedImage& dst)
    {
        const size_t HEADER_SIZE = 4 + 124;     // "DDS " + DDS_HEADER
        if (src.size() < HEADER_SIZE || memcmp(src.data(), "DDS ", 4) != 0)
        {
            return false;
        }
        const unsigned char* header = src.data() + 4;
        auto read32 = [header](size_t offset) { uint32_t value; memcpy(&value, header + offset, sizeof(value)); return value; };
        unsigned int nHeight = read32(8);
        unsigned int nWidth = read32(12);
        unsigned int nMipMapCount = read32(24);
        uint32_t fourCC = read32(80);

        const uint32_t FOURCC_DXT1 = 0x31545844;    // "DXT1" in ASCII
        const uint32_t FOURCC_DXT3 = 0x33545844;    // "DXT3"
        const uint32_t FOURCC_DXT5 = 0x35545844;    // "DXT5"
        unsigned int nBlockSize = 16;
        switch (fourCC)
        {
        case FOURCC_DXT1:
            dst.format = MDKGLTF_IMAGE_BC1;
            nBlockSize = 8;
            break;
        case FOURCC_DXT3:
            dst.format = MDKGLTF_IMAGE_BC2;
            break;
        case FOURCC_DXT5:
            dst.format = MDKGLTF_IMAGE_BC3;
            break;
        default:
            dst.format = MDKGLTF_IMAGE_NONE;
            return false;
        }
        if (nWidth == 0 || nHeight == 0)
        {
            dst.format = MDKGLTF_IMAGE_NONE;
            return false;
        }

        // ミップマップのレベルごとの大きさを足していく。ファイルに入っているレベルまでにする
        if (nMipMapCount == 0)
        {
            nMipMapCount = 1;
        }
        size_t nAvailable = src.size() - HEADER_SIZE;
        size_t nTotal = 0;
        unsigned int nLevels = 0;
        unsigned int w = nWidth, h = nHeight;
        for (unsigned int level = 0; level < nMipMapCount; level++)
        {
            size_t nSize = (size_t)((w + 3) / 4) * ((h + 3) / 4) * nBlockSize;
            if (nTotal + nSize > nAvailable)
            {
                break;
            }
            nTotal += nSize;
            nLevels++;
            if (w == 1 && h == 1)
            {
                break;
            }
            w = (std::max)(1u, w / 2);
            h = (std::max)(1u, h / 2);
        }
        if (nLevels == 0)
        {
            dst.format = MDKGLTF_IMAGE_NONE;
            return false;
        }

        dst.pixels.assign(src.begin() + HEADER_SIZE, src.begin() + HEADER_SIZE + nTotal);
        dst.nWidth = nWidth;
        dst.nHeight = nHeight;
        dst.nMipCount = nLevels;
        return true;
    }

    // 中身で形式を判断する (glTF の mimeType は image/png と image/jpeg だけなので、uri の拡張子や mimeType は見ない)
    bool DecodeImage(const std::vector<uint8_t>& src, DecodedImage& dst)
    {
        static const unsigned char PNG_SIGNATURE[8] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A };
        if (src.size() >= 8 && memcmp(src.data(), PNG_SIGNATURE, 8) == 0)
        {
            return DecodePNG(src, dst);
        }
        if (src.size() >= 4 && memcmp(src.data(), "DDS ", 4) == 0)
        {
            return DecodeDDS(src, dst);
        }
        return false;   // JPEG などは読まない
    }

    MDKglTFAlphaMode ConvertAlphaMode(AlphaMode alphaMode)
    {
        switch (alphaMode)
        {
        case ALPHA_MASK:
            return MDKGLTF_ALPHA_MASK;
        case ALPHA_BLEND:
            return MDKGLTF_ALPHA_BLEND;
        default:
            return MDKGLTF_ALPHA_OPAQUE;
        }
    }

    // .gltf か .glb を開いて manifest (JSON) を読み、リソースを読む reader を返す
    std::unique_ptr<GLTFResourceReader> OpenResourceReader(std::unique_ptr<IStreamReader> streamReader, const fs::path& pathFile, std::string& manifest)
    {
        fs::path pathFileExt = pathFile.extension();

        auto MakePathExt = [](const std::string& ext)
        {
            return "." + ext;
        };

        std::unique_ptr<GLTFResourceReader> resourceReader;

        // If the file has a '.gltf' extension then create a GLTFResourceReader
        if (pathFileExt == MakePathExt(GLTF_EXTENSION))
        {
            auto gltfStream = streamReader->GetInputStream(pathFile.u8string()); // Pass a UTF-8 encoded filename to GetInputString
            auto gltfResourceReader = std::make_unique<GLTFResourceReader>(std::move(streamReader));

            std::stringstream manifestStream;

            // Read the contents of the glTF file into a string using a std::stringstream
            manifestStream << gltfStream->rdbuf();
            manifest = manifestStream.str();

            resourceReader = std::move(gltfResourceReader);
        }

        // If the file has a '.glb' extension then create a GLBResourceReader. This class derives
        // from GLTFResourceReader and adds support for reading manifests from a GLB container's
        // JSON chunk and resource data from the binary chunk.
        if (pathFileExt == MakePathExt(GLB_EXTENSION))
        {
            auto glbStream = streamReader->GetInputStream(pathFile.u8string()); // Pass a UTF-8 encoded filename to GetInputString
            auto glbResourceReader = std::make_unique<GLBResourceReader>(std::move(streamReader), std::move(glbStream));

            manifest = glbResourceReader->GetJson(); // Get the manifest from the JSON chunk

            resourceReader = std::move(glbResourceReader);
        }

        return resourceReader;   // どちらの拡張子でもなければ NULL
    }
}

// マテリアルを読む
void CMDKglTF::MDKglTFData::ReadMaterials(const Document& document)
{
    materials.resize(document.materials.Size());
    for (size_t i = 0; i < document.materials.Size(); i++)
    {
        const Microsoft::glTF::Material& src = document.materials[i];
        Material& dst = materials[i];
        MDKglTFMaterial& mat = dst.material;
        dst.name = src.name;

        mat.pszName = NULL;
        mat.baseColorFactor[0] = src.metallicRoughness.baseColorFactor.r;
        mat.baseColorFactor[1] = src.metallicRoughness.baseColorFactor.g;
        mat.baseColorFactor[2] = src.metallicRoughness.baseColorFactor.b;
        mat.baseColorFactor[3] = src.metallicRoughness.baseColorFactor.a;
        mat.nBaseColorTexture = GetIndexFromId(document.textures, src.metallicRoughness.baseColorTexture.textureId);
        mat.nBaseColorTexCoord = (int)src.metallicRoughness.baseColorTexture.texCoord;
        mat.metallicFactor = src.metallicRoughness.metallicFactor;
        mat.roughnessFactor = src.metallicRoughness.roughnessFactor;
        mat.nMetallicRoughnessTexture = GetIndexFromId(document.textures, src.metallicRoughness.metallicRoughnessTexture.textureId);
        mat.nMetallicRoughnessTexCoord = (int)src.metallicRoughness.metallicRoughnessTexture.texCoord;

        mat.nNormalTexture = GetIndexFromId(document.textures, src.normalTexture.textureId);
        mat.nNormalTexCoord = (int)src.normalTexture.texCoord;
        mat.normalScale = src.normalTexture.scale;
        mat.nOcclusionTexture = GetIndexFromId(document.textures, src.occlusionTexture.textureId);
        mat.nOcclusionTexCoord = (int)src.occlusionTexture.texCoord;
        mat.occlusionStrength = src.occlusionTexture.strength;
        mat.nEmissiveTexture = GetIndexFromId(document.textures, src.emissiveTexture.textureId);
        mat.nEmissiveTexCoord = (int)src.emissiveTexture.texCoord;
        mat.emissiveFactor[0] = src.emissiveFactor.r;
        mat.emissiveFactor[1] = src.emissiveFactor.g;
        mat.emissiveFactor[2] = src.emissiveFactor.b;

        mat.alphaMode = ConvertAlphaMode(src.alphaMode);
        mat.alphaCutoff = src.alphaCutoff;
        mat.bDoubleSided = src.doubleSided;
    }
}

// ReadMeshes で同じデータを 2 回読まないための表
struct CMDKglTF::MDKglTFData::PrimitiveCache
{
    // POSITION, NORMAL, TEXCOORD_0, JOINTS_0, WEIGHTS_0 の accessor ID の組み合わせ -> vertexData のインデックス
    std::map<std::tuple<std::string, std::string, std::string, std::string, std::string>, int> vertexDataMap;
    // indices の accessor ID (なければ POSITION の accessor ID), モード -> indexData のインデックス
    std::map<std::tuple<std::string, std::string, int>, int> indexDataMap;
    // KHR_draco_mesh_compression の bufferView ID -> vertexData と indexData のインデックス
    std::map<std::string, std::pair<int, int>> dracoDataMap;
};

// メッシュを読む。頂点データとインデックスデータは、同じ accessor (Draco なら同じ bufferView) を 1 回だけ読む
void CMDKglTF::MDKglTFData::ReadMeshes(const Document& document, const GLTFResourceReader& reader)
{
    PrimitiveCache cache;
    meshes.resize(document.meshes.Size());
    for (size_t i = 0; i < document.meshes.Size(); i++)
    {
        const Microsoft::glTF::Mesh& src = document.meshes[i];
        Mesh& dst = meshes[i];
        dst.name = src.name;
        dst.primitives.resize(src.primitives.size());

        for (size_t j = 0; j < src.primitives.size(); j++)
        {
            const MeshPrimitive& primitive = src.primitives[j];
            Primitive& data = dst.primitives[j];
            data.nMaterial = GetIndexFromId(document.materials, primitive.materialId);
            if (!ReadDracoPrimitive(document, reader, primitive, cache, data))
            {
                ReadAccessorPrimitive(document, reader, primitive, cache, data);
            }
        }
    }
    SetMeshViews();
}

// Draco で圧縮された primitive は、accessor ではなく拡張の bufferView から頂点とインデックスを一緒に取り出す。
// Draco で圧縮されていなければ何もせずに false を返す
bool CMDKglTF::MDKglTFData::ReadDracoPrimitive(const Document& document, const GLTFResourceReader& reader, const MeshPrimitive& primitive,
    PrimitiveCache& cache, Primitive& data)
{
    DracoPrimitive draco;
    if (!GetDracoPrimitive(document, primitive, draco))
    {
        return false;
    }

    auto itDraco = cache.dracoDataMap.find(draco.bufferViewId);
    if (itDraco != cache.dracoDataMap.end())
    {
        data.nVertexData = itDraco->second.first;
        data.nIndexData = itDraco->second.second;
        return true;
    }

    VertexData vertex;
    std::vector<unsigned int> indices;
    DecodeDracoPrimitive(document, reader, draco, vertex.positions, vertex.normals, vertex.texCoords,
        vertex.joints, vertex.weights, indices);

    data.nVertexData = (int)vertexData.size();
    vertexData.push_back(std::move(vertex));

    // 面があれば三角形リスト (Draco は三角形と点群だけを扱う)
    data.nIndexData = -1;
    if (!indices.empty() && (primitive.mode == MESH_TRIANGLES || primitive.mode == MESH_TRIANGLE_STRIP || primitive.mode == MESH_TRIANGLE_FAN))
    {
        data.nIndexData = (int)indexData.size();
        indexData.push_back(std::move(indices));
    }
    cache.dracoDataMap[draco.bufferViewId] = std::make_pair(data.nVertexData, data.nIndexData);
    return true;
}

// accessor で書かれた primitive の頂点とインデックスを読む
void CMDKglTF::MDKglTFData::ReadAccessorPrimitive(const Document& document, const GLTFResourceReader& reader, const MeshPrimitive& primitive,
    PrimitiveCache& cache, Primitive& data)
{
    std::string positionId = primitive.GetAttributeAccessorId(ACCESSOR_POSITION);
    std::string normalId;
    std::string texCoordId;
    primitive.TryGetAttributeAccessorId(ACCESSOR_NORMAL, normalId);
    primitive.TryGetAttributeAccessorId(ACCESSOR_TEXCOORD_0, texCoordId);
    // スキンは JOINTS_0 と WEIGHTS_0 の両方があるときだけ読む
    std::string jointsId;
    std::string weightsId;
    if (!primitive.TryGetAttributeAccessorId(ACCESSOR_JOINTS_0, jointsId) || !primitive.TryGetAttributeAccessorId(ACCESSOR_WEIGHTS_0, weightsId))
    {
        jointsId.clear();
        weightsId.clear();
    }

    auto key = std::make_tuple(positionId, normalId, texCoordId, jointsId, weightsId);
    auto it = cache.vertexDataMap.find(key);
    if (it != cache.vertexDataMap.end())
    {
        // 前の primitive と同じ頂点データ
        data.nVertexData = it->second;
    }
    else
    {
        VertexData vertex;
        vertex.positions = MeshPrimitiveUtils::GetPositions(document, reader, document.accessors.Get(positionId));
        if (!normalId.empty())
        {
            vertex.normals = MeshPrimitiveUtils::GetNormals(document, reader, document.accessors.Get(normalId));
        }
        if (!texCoordId.empty())
        {
            vertex.texCoords = MeshPrimitiveUtils::GetTexCoords(document, reader, document.accessors.Get(texCoordId));
        }
        if (!jointsId.empty())
        {
            vertex.joints = ReadJoints(document, reader, document.accessors.Get(jointsId));
            vertex.weights = ReadWeights(document, reader, document.accessors.Get(weightsId));
        }
        data.nVertexData = (int)vertexData.size();
        vertexData.push_back(std::move(vertex));
        cache.vertexDataMap[key] = data.nVertexData;
    }

    data.nIndexData = -1;
    if (primitive.mode == MESH_TRIANGLES || primitive.mode == MESH_TRIANGLE_STRIP || primitive.mode == MESH_TRIANGLE_FAN)
    {
        // 同じ indices の accessor (インデックスがなければ同じ POSITION の accessor) とモードなら同じ三角形リストになる
        auto indexKey = std::make_tuple(primitive.indicesAccessorId, primitive.indicesAccessorId.empty() ? positionId : std::string(),
            (int)primitive.mode);
        auto itIndex = cache.indexDataMap.find(indexKey);
        if (itIndex != cache.indexDataMap.end())
        {
            data.nIndexData = itIndex->second;
        }
        else
        {
            // インデックスがない場合は 0, 1, 2, ... を作ってくれる
            std::vector<uint32_t> indices = MeshPrimitiveUtils::GetTriangulatedIndices32(document, reader, primitive);
            data.nIndexData = (int)indexData.size();
            indexData.emplace_back(indices.begin(), indices.end());
            cache.indexDataMap[indexKey] = data.nIndexData;
        }
    }
}

// 頂点データとメッシュの、呼び出し側に返す形を作る。配列のサイズが決まってから (ReadMeshes の最後に) 呼ぶ
void CMDKglTF::MDKglTFData::SetMeshViews()
{
    for (VertexData& vertex : vertexData)
    {
        // JOINTS_0 と WEIGHTS_0 は、両方が頂点の数だけあるときだけ使う
        const size_t nVertexCount = vertex.positions.size() / 3;
        if (vertex.joints.size() != nVertexCount * 4 || vertex.weights.size() != nVertexCount * 4)
        {
            vertex.joints.clear();
            vertex.weights.clear();
        }

        vertex.view.nVertexCount = (unsigned int)nVertexCount;
        vertex.view.pPositions = vertex.positions.empty() ? NULL : vertex.positions.data();
        vertex.view.pNormals = vertex.normals.empty() ? NULL : vertex.normals.data();
        vertex.view.pTexCoords = vertex.texCoords.empty() ? NULL : vertex.texCoords.data();
        vertex.view.pJoints = vertex.joints.empty() ? NULL : vertex.joints.data();
        vertex.view.pWeights = vertex.weights.empty() ? NULL : vertex.weights.data();
    }
    for (Mesh& mesh : meshes)
    {
        mesh.views.resize(mesh.primitives.size());
        for (size_t j = 0; j < mesh.primitives.size(); j++)
        {
            const Primitive& data = mesh.primitives[j];
            const MDKglTFVertexData& vertex = vertexData[data.nVertexData].view;
            MDKglTFPrimitive& view = mesh.views[j];
            view.nVertexData = data.nVertexData;
            view.nVertexCount = vertex.nVertexCount;
            view.pPositions = vertex.pPositions;
            view.pNormals = vertex.pNormals;
            view.pTexCoords = vertex.pTexCoords;
            view.pJoints = vertex.pJoints;
            view.pWeights = vertex.pWeights;
            view.nIndexCount = 0;
            view.pIndices = NULL;
            view.nIndexData = -1;
            if (data.nIndexData >= 0 && !indexData[data.nIndexData].empty())
            {
                const std::vector<unsigned int>& indices = indexData[data.nIndexData];
                view.nIndexCount = (unsigned int)indices.size();
                view.pIndices = indices.data();
                view.nIndexData = data.nIndexData;
            }
            view.nMaterial = data.nMaterial;
        }
    }
}

// ノードを読む (変換、子、MSFT_lod、MSFT_screencoverage、KHR_node_visibility)。親は子から決める
void CMDKglTF::MDKglTFData::ReadNodes(const Document& document)
{
    nodes.resize(document.nodes.Size());
    for (size_t i = 0; i < document.nodes.Size(); i++)
    {
        const Microsoft::glTF::Node& src = document.nodes[i];
        Node& dst = nodes[i];
        MDKglTFNode& view = dst.view;
        dst.name = src.name;

        view.nParent = -1;
        view.nMesh = GetIndexFromId(document.meshes, src.meshId);
        view.nSkin = (view.nMesh >= 0) ? GetIndexFromId(document.skins, src.skinId) : -1;   // skin はメッシュのあるノードだけ
        view.translation[0] = src.translation.x;
        view.translation[1] = src.translation.y;
        view.translation[2] = src.translation.z;
        view.rotation[0] = src.rotation.x;
        view.rotation[1] = src.rotation.y;
        view.rotation[2] = src.rotation.z;
        view.rotation[3] = src.rotation.w;
        view.scale[0] = src.scale.x;
        view.scale[1] = src.scale.y;
        view.scale[2] = src.scale.z;

        memcpy(dst.restTranslation, view.translation, sizeof(dst.restTranslation));
        memcpy(dst.restRotation, view.rotation, sizeof(dst.restRotation));
        memcpy(dst.restScale, view.scale, sizeof(dst.restScale));

        // matrix と TRS はどちらか一方だけが指定される
        dst.bMatrix = src.GetTransformationType() == TRANSFORMATION_MATRIX;
        if (dst.bMatrix)
        {
            memcpy(view.localMatrix, src.matrix.values.data(), sizeof(view.localMatrix));
        }
        else
        {
            MakeMatrixFromTRS(view.translation, view.rotation, view.scale, view.localMatrix);
        }

        for (const std::string& childId : src.children)
        {
            int nChild = GetIndexFromId(document.nodes, childId);
            if (nChild >= 0)
            {
                dst.children.push_back(nChild);
            }
        }

        // MSFT_lod : ids は LOD 1, 2, ... のノード。範囲外と自分自身は使わない
        std::vector<double> values;
        auto itLod = src.extensions.find("MSFT_lod");
        if (itLod != src.extensions.end() && ReadNumberArray(itLod->second, "ids", values))
        {
            for (double value : values)
            {
                int nLod = (int)value;
                if (nLod >= 0 && nLod < (int)document.nodes.Size() && nLod != (int)i)
                {
                    dst.lods.push_back(nLod);
                }
            }
        }
        if (!src.extras.empty() && ReadNumberArray(src.extras, "MSFT_screencoverage", values))
        {
            for (double value : values)
            {
                dst.screenCoverages.push_back((float)value);
            }
        }

        // KHR_node_visibility : visible が false のノードは (子孫も) 描かない。書かれていなければ表示する
        view.bVisible = true;
        auto itVisibility = src.extensions.find("KHR_node_visibility");
        if (itVisibility != src.extensions.end())
        {
            ReadBool(itVisibility->second, "visible", &view.bVisible);
        }
    }
    for (size_t i = 0; i < nodes.size(); i++)
    {
        Node& node = nodes[i];
        for (int nChild : node.children)
        {
            nodes[nChild].view.nParent = (int)i;
        }
        node.view.pszName = node.name.c_str();
        node.view.nChildCount = (unsigned int)node.children.size();
        node.view.pChildren = node.children.empty() ? NULL : node.children.data();
        node.view.nLodCount = (unsigned int)node.lods.size();
        node.view.pLods = node.lods.empty() ? NULL : node.lods.data();
        node.view.nScreenCoverageCount = (unsigned int)node.screenCoverages.size();
        node.view.pScreenCoverages = node.screenCoverages.empty() ? NULL : node.screenCoverages.data();
    }
}

// ルートノード : デフォルトのシーン、なければ最初のシーン、シーンがなければ親のないノード。ReadNodes の後に呼ぶ
void CMDKglTF::MDKglTFData::ReadRootNodes(const Document& document)
{
    const Scene* pScene = NULL;
    if (document.HasDefaultScene())
    {
        pScene = &document.GetDefaultScene();
    }
    else if (document.scenes.Size() > 0)
    {
        pScene = &document.scenes[0];
    }
    if (pScene != NULL)
    {
        for (const std::string& nodeId : pScene->nodes)
        {
            int nNode = GetIndexFromId(document.nodes, nodeId);
            if (nNode >= 0)
            {
                rootNodes.push_back(nNode);
            }
        }
    }
    else
    {
        for (size_t i = 0; i < nodes.size(); i++)
        {
            if (nodes[i].view.nParent < 0)
            {
                rootNodes.push_back((int)i);
            }
        }
    }
}

// skin を読む。joint のノードがない、inverseBindMatrices の数が足りないなど、使えない skin は joint を 0 個にする
void CMDKglTF::MDKglTFData::ReadSkins(const Document& document, const GLTFResourceReader& reader)
{
    static const float IDENTITY[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };

    skins.resize(document.skins.Size());
    for (size_t i = 0; i < document.skins.Size(); i++)
    {
        const Microsoft::glTF::Skin& src = document.skins[i];
        Skin& dst = skins[i];
        dst.name = src.name;
        dst.view.nSkeleton = GetIndexFromId(document.nodes, src.skeletonId);

        bool bValid = !src.jointIds.empty();
        for (const std::string& jointId : src.jointIds)
        {
            int nJoint = GetIndexFromId(document.nodes, jointId);
            if (nJoint < 0)
            {
                bValid = false;
                break;
            }
            dst.joints.push_back(nJoint);
        }

        if (bValid)
        {
            const size_t nJointCount = dst.joints.size();
            if (src.inverseBindMatricesAccessorId.empty())
            {
                // なければ単位行列 (joint のノードがバインド時の姿勢でモデルの原点にある)
                for (size_t j = 0; j < nJointCount; j++)
                {
                    dst.inverseBindMatrices.insert(dst.inverseBindMatrices.end(), IDENTITY, IDENTITY + 16);
                }
            }
            else
            {
                // float の MAT4 で、joint の数以上あること
                try
                {
                    const Accessor& accessor = document.accessors.Get(src.inverseBindMatricesAccessorId);
                    if (accessor.type == TYPE_MAT4 && accessor.count >= nJointCount)
                    {
                        dst.inverseBindMatrices = reader.ReadBinaryData<float>(document, accessor);
                    }
                } catch (const std::exception&) {
                    dst.inverseBindMatrices.clear();
                }
                bValid = dst.inverseBindMatrices.size() >= nJointCount * 16;
                dst.inverseBindMatrices.resize(bValid ? nJointCount * 16 : 0);
            }
        }
        if (!bValid)
        {
            dst.joints.clear();
            dst.inverseBindMatrices.clear();
        }

        dst.view.pszName = dst.name.c_str();
        dst.view.nJointCount = (unsigned int)dst.joints.size();
        dst.view.pJoints = dst.joints.empty() ? NULL : dst.joints.data();
        dst.view.pInverseBindMatrices = dst.inverseBindMatrices.empty() ? NULL : dst.inverseBindMatrices.data();
    }
}

// ノードのワールド行列を計算する。ReadNodes の後に呼ぶ
void CMDKglTF::MDKglTFData::ComputeWorldMatrices()
{
    // ワールド行列 : 親のないノードから順に 親のワールド行列 * ローカル行列
    std::vector<bool> visited(nodes.size(), false);
    auto propagate = [this, &visited](std::vector<int>& stack)
    {
        while (!stack.empty())
        {
            int nNode = stack.back();
            stack.pop_back();
            if (visited[nNode])
            {
                continue;   // 不正なファイルで循環していても止まるように
            }
            visited[nNode] = true;
            const Node& node = nodes[nNode];
            for (int nChild : node.children)
            {
                MDKglTFNode& child = nodes[nChild].view;
                MultiplyMatrix(node.view.worldMatrix, child.localMatrix, child.worldMatrix);
                stack.push_back(nChild);
            }
        }
    };
    std::vector<int> stack;
    for (size_t i = 0; i < nodes.size(); i++)
    {
        if (nodes[i].view.nParent < 0)
        {
            memcpy(nodes[i].view.worldMatrix, nodes[i].view.localMatrix, sizeof(float) * 16);
            stack.push_back((int)i);
        }
    }
    propagate(stack);

    // MSFT_lod : 親のない LOD ノードは、元のノードの親の下に置いたときのワールド行列にし、子孫も計算し直す
    for (size_t i = 0; i < nodes.size(); i++)
    {
        const Node& node = nodes[i];
        if (node.view.nParent < 0)
        {
            continue;   // 元のノードがルートなら、LOD ノードもルートのまま (ワールド行列 = ローカル行列)
        }
        const MDKglTFNode& parent = nodes[node.view.nParent].view;
        for (int nLod : node.lods)
        {
            MDKglTFNode& lod = nodes[nLod].view;
            if (lod.nParent >= 0)
            {
                continue;
            }
            std::vector<int> subtree(1, nLod);
            std::vector<int> work(1, nLod);
            while (!work.empty())
            {
                int n = work.back();
                work.pop_back();
                visited[n] = false;
                for (int nChild : nodes[n].children)
                {
                    if (visited[nChild])
                    {
                        work.push_back(nChild);
                    }
                }
            }
            MultiplyMatrix(parent.worldMatrix, lod.localMatrix, lod.worldMatrix);
            propagate(subtree);
        }
    }

    for (size_t i = 0; i < nodes.size(); i++)
    {
        if (!visited[i])
        {
            SetIdentity(nodes[i].view.worldMatrix);
        }
    }
}

// テクスチャとサンプラーを読む
void CMDKglTF::MDKglTFData::ReadTextures(const Document& document)
{
    textures.resize(document.textures.Size());
    for (size_t i = 0; i < document.textures.Size(); i++)
    {
        const Texture& src = document.textures[i];
        MDKglTFTexture& dst = textures[i];
        dst.nImage = GetIndexFromId(document.images, src.imageId);
        dst.nMagFilter = -1;
        dst.nMinFilter = -1;
        dst.nWrapS = -1;
        dst.nWrapT = -1;
        if (!src.samplerId.empty() && document.samplers.Has(src.samplerId))
        {
            const Sampler& sampler = document.samplers.Get(src.samplerId);
            dst.nMagFilter = sampler.magFilter.HasValue() ? (int)sampler.magFilter.Get() : -1;
            dst.nMinFilter = sampler.minFilter.HasValue() ? (int)sampler.minFilter.Get() : -1;
            dst.nWrapS = (int)sampler.wrapS;
            dst.nWrapT = (int)sampler.wrapT;
        }
    }
}

// 画像を読む (uri のファイル、data URI、bufferView)。読めない画像があっても、ほかのデータは使えるので続ける
void CMDKglTF::MDKglTFData::ReadImages(const Document& document, const GLTFResourceReader& reader)
{
    images.resize(document.images.Size());
    for (size_t i = 0; i < document.images.Size(); i++)
    {
        const Microsoft::glTF::Image& src = document.images[i];
        Image& dst = images[i];
        dst.name = src.name;
        dst.uri = (src.uri.compare(0, 5, "data:") == 0) ? std::string() : src.uri;

        DecodedImage decoded;
        try
        {
            std::vector<uint8_t> data = reader.ReadBinaryData(document, src);
            DecodeImage(data, decoded);
        } catch (const std::exception&) {
            decoded = DecodedImage();
        }
        dst.pixels.swap(decoded.pixels);

        MDKglTFImage& view = dst.view;
        view.pszName = dst.name.c_str();
        view.pszUri = dst.uri.c_str();
        view.format = dst.pixels.empty() ? MDKGLTF_IMAGE_NONE : decoded.format;
        view.nWidth = decoded.nWidth;
        view.nHeight = decoded.nHeight;
        view.nMipCount = dst.pixels.empty() ? 0 : decoded.nMipCount;
        view.nDataSize = (unsigned int)dst.pixels.size();
        view.pData = dst.pixels.empty() ? NULL : dst.pixels.data();
    }
}

// アニメーションを読む。channel のノードはノードのインデックスにするので、document のノードと同じ順番で読んだ後に呼ぶ。
// 読めないサンプラーや使えない channel があっても、モデルの表示はできるので飛ばして続ける
void CMDKglTF::MDKglTFData::ReadAnimations(const Document& document, const GLTFResourceReader& reader)
{
    animations.resize(document.animations.Size());
    for (size_t i = 0; i < document.animations.Size(); i++)
    {
        const Microsoft::glTF::Animation& src = document.animations[i];    // このスコープでは Animation は MDKglTFData::Animation
        Animation& dst = animations[i];
        dst.name = src.name;

        dst.samplers.resize(src.samplers.Size());
        dst.samplerViews.resize(src.samplers.Size());
        for (size_t j = 0; j < src.samplers.Size(); j++)
        {
            ReadAnimationSampler(document, reader, src.samplers[j], dst.samplers[j].times, dst.samplers[j].values, dst.samplerViews[j]);
        }

        for (size_t j = 0; j < src.channels.Size(); j++)
        {
            const AnimationChannel& channel = src.channels[j];
            MDKglTFAnimationChannel view;
            view.nSampler = GetIndexFromId(src.samplers, channel.samplerId);
            view.nNode = GetIndexFromId(document.nodes, channel.target.nodeId);
            if (view.nSampler < 0 || view.nNode < 0 || !ConvertAnimationPath(channel.target.path, view.path))
            {
                continue;   // ノードのない channel (拡張で対象を指定するもの) や、知らない path
            }
            // 値の数が path に合わなければ使えない (weights はノードのメッシュのターゲットの数だが、モーフは未対応なので調べない)
            const MDKglTFAnimationSampler& sampler = dst.samplerViews[view.nSampler];
            unsigned int nExpected = (view.path == MDKGLTF_PATH_ROTATION) ? 4 : (view.path == MDKGLTF_PATH_WEIGHTS) ? 0 : 3;
            if (sampler.nKeyCount == 0 || (nExpected != 0 && sampler.nComponentCount != nExpected))
            {
                continue;
            }
            // glTF では matrix のノードはアニメーションの対象にできないが、そういうファイルもあるので、
            // 行列を TRS に分解して TRS のノードとして動かす (channel が動かさない成分は分解した値のまま)
            Node& node = nodes[view.nNode];
            if (node.bMatrix && view.path != MDKGLTF_PATH_WEIGHTS)
            {
                DecomposeMatrix(node.view.localMatrix, node.view.translation, node.view.rotation, node.view.scale);
                memcpy(node.restTranslation, node.view.translation, sizeof(node.restTranslation));
                memcpy(node.restRotation, node.view.rotation, sizeof(node.restRotation));
                memcpy(node.restScale, node.view.scale, sizeof(node.restScale));
                node.bMatrix = false;   // localMatrix はアニメーションを適用するまでファイルの行列のまま
            }
            dst.channels.push_back(view);
        }
    }
    // 配列のサイズが決まってからポインタを取る
    for (Animation& animation : animations)
    {
        MDKglTFAnimation& view = animation.view;
        view.pszName = animation.name.c_str();
        view.nChannelCount = (unsigned int)animation.channels.size();
        view.pChannels = animation.channels.empty() ? NULL : animation.channels.data();
        for (size_t j = 0; j < animation.samplers.size(); j++)
        {
            const AnimationSampler& sampler = animation.samplers[j];
            animation.samplerViews[j].pTimes = sampler.times.empty() ? NULL : sampler.times.data();
            animation.samplerViews[j].pValues = sampler.values.empty() ? NULL : sampler.values.data();
        }
        view.nSamplerCount = (unsigned int)animation.samplerViews.size();
        view.pSamplers = animation.samplerViews.empty() ? NULL : animation.samplerViews.data();
        view.startTime = 0.0f;
        view.endTime = 0.0f;
        for (size_t j = 0; j < animation.channels.size(); j++)
        {
            const std::vector<float>& times = animation.samplers[animation.channels[j].nSampler].times;
            view.startTime = (j == 0) ? times.front() : (std::min)(view.startTime, times.front());
            view.endTime = (j == 0) ? times.back() : (std::max)(view.endTime, times.back());
        }
    }
}

// アニメーション nAnimation が動かすノードの TRS をファイルの値に戻し、行列を計算し直す
void CMDKglTF::MDKglTFData::ResetAnimatedNodes(int nAnimation)
{
    std::vector<int> changed;
    for (const MDKglTFAnimationChannel& channel : animations[nAnimation].channels)
    {
        Node& node = nodes[channel.nNode];
        if (node.bMatrix)
        {
            continue;
        }
        memcpy(node.view.translation, node.restTranslation, sizeof(node.restTranslation));
        memcpy(node.view.rotation, node.restRotation, sizeof(node.restRotation));
        memcpy(node.view.scale, node.restScale, sizeof(node.restScale));
        MakeMatrixFromTRS(node.view.translation, node.view.rotation, node.view.scale, node.view.localMatrix);
        changed.push_back(channel.nNode);
    }
    UpdateWorldMatrices(changed);
}

// localMatrix が変わったノード (changed) とその子孫のワールド行列を計算し直す。
// MSFT_lod の LOD ノード (シーンの階層に入っていない) は、元のノードの親の下に置いたときの値にする (ComputeWorldMatrices と同じ)
void CMDKglTF::MDKglTFData::UpdateWorldMatrices(const std::vector<int>& changed)
{
    if (changed.empty())
    {
        return;
    }
    std::vector<char> bChanged(nodes.size(), 0);
    for (int n : changed)
    {
        bChanged[n] = 1;
    }
    std::vector<char> visited(nodes.size(), 0);
    std::vector<int> stack;
    float identity[16];
    SetIdentity(identity);
    for (int nRoot : changed)
    {
        // 祖先も変わったノードは、祖先からたどるときに計算する
        bool bAncestorChanged = false;
        for (int p = nodes[nRoot].view.nParent, nDepth = 0; p >= 0 && nDepth < (int)nodes.size(); p = nodes[p].view.nParent, nDepth++)
        {
            if (bChanged[p])
            {
                bAncestorChanged = true;
                break;
            }
        }
        if (bAncestorChanged || visited[nRoot])
        {
            continue;
        }
        MDKglTFNode& root = nodes[nRoot].view;
        const float* pParent = (root.nParent >= 0) ? nodes[root.nParent].view.worldMatrix : identity;
        MultiplyMatrix(pParent, root.localMatrix, root.worldMatrix);
        stack.push_back(nRoot);
        while (!stack.empty())
        {
            int nNode = stack.back();
            stack.pop_back();
            if (visited[nNode])
            {
                continue;   // 不正なファイルで循環していても止まるように
            }
            visited[nNode] = 1;
            const Node& node = nodes[nNode];
            for (int nChild : node.children)
            {
                MDKglTFNode& child = nodes[nChild].view;
                MultiplyMatrix(node.view.worldMatrix, child.localMatrix, child.worldMatrix);
                stack.push_back(nChild);
            }
            const float* pLodParent = (node.view.nParent >= 0) ? nodes[node.view.nParent].view.worldMatrix : identity;
            for (int nLod : node.lods)
            {
                MDKglTFNode& lod = nodes[nLod].view;
                if (lod.nParent < 0)
                {
                    MultiplyMatrix(pLodParent, lod.localMatrix, lod.worldMatrix);
                    stack.push_back(nLod);
                }
            }
        }
    }
}

CMDKglTF* CMDKglTF::GetInstance()
{
    static CMDKglTF instance;
    return &instance;
}

// 読み込んだ全モデル (読み込んだ順)
struct CMDKglTF::ModelList
{
    std::vector<MDKglTFData*> models;
};

CMDKglTF::CMDKglTF()
    : m_pModels(new ModelList())
    , m_pData(NULL)
    , m_nSelected(-1)
{
    return;
}

CMDKglTF::~CMDKglTF()
{
    Clear();
    delete m_pModels;
    m_pModels = NULL;
    return;
}

int CMDKglTF::GetModelCount() const
{
    return (int)m_pModels->models.size();
}

bool CMDKglTF::SelectModel(int nModel)
{
    if (nModel < 0 || nModel >= GetModelCount())
    {
        return false;
    }
    m_nSelected = nModel;
    m_pData = m_pModels->models[nModel];
    return true;
}

int CMDKglTF::GetSelectedModel() const
{
    return m_nSelected;
}

void CMDKglTF::Clear()
{
    for (MDKglTFData* pData : m_pModels->models)
    {
        delete pData;
    }
    m_pModels->models.clear();
    m_pData = NULL;
    m_nSelected = -1;
}

bool CMDKglTF::LoadglTF(const TCHAR* pszName)
{
    try
    {
        fs::path path = pszName;
        if (path.is_relative())
        {
            auto pathCurrent = fs::current_path();

            // Convert the relative path into an absolute path by appending the command line argument to the current path
            pathCurrent /= path;
            pathCurrent.swap(path);
        }
        if (!path.has_filename())
        {
            throw std::runtime_error("Command line argument path has no filename");
        }
        if (!path.has_extension())
        {
            throw std::runtime_error("Command line argument path has no filename extension");
        }

        // Pass the absolute path, without the filename, to the stream reader
        return LoadModel(std::make_unique<StreamReader>(path.parent_path()), path.filename());

    } catch (const std::runtime_error&) {

        return false;
    }

    return true;
}

bool CMDKglTF::LoadglTFResource(const TCHAR* pszName)
{
    try
    {
        fs::path path = pszName;
        if (!path.has_extension())
        {
            return false;
        }
        return LoadModel(std::make_unique<ResourceStreamReader>(g_hModule), path);

    } catch (const std::runtime_error&) {

        return false;
    }
}

// pathFile は streamReader に渡すファイル名 (.gltf か .glb)
bool CMDKglTF::LoadModel(std::unique_ptr<IStreamReader> streamReader, const fs::path& pathFile)
{
    std::string manifest;
    std::unique_ptr<GLTFResourceReader> resourceReader = OpenResourceReader(std::move(streamReader), pathFile, manifest);
    if (!resourceReader)
    {
        return false;
    }

    Document document;

    try
    {
        document = Deserialize(manifest);

    } catch (const GLTFException&) {
        return false;
    }

    // 新しいモデルとして読む (読めたら追加して選ぶ。前のモデルはそのまま持っておく)
    MDKglTFData* pData = new MDKglTFData();

    try
    {
        pData->ReadMaterials(document);
        pData->ReadMeshes(document, *resourceReader);
        pData->ReadNodes(document);
        pData->ReadRootNodes(document);
        pData->ReadSkins(document, *resourceReader);
        pData->ComputeWorldMatrices();
        pData->ReadAnimations(document, *resourceReader);  // ノードの後に読む
        pData->ReadTextures(document);
        pData->ReadImages(document, *resourceReader);

    } catch (const std::exception&) {
        delete pData;   // GLTFException のほか、uri のファイルが開けないとき (std::runtime_error) も
        return false;
    }

    m_pModels->models.push_back(pData);
    SelectModel(GetModelCount() - 1);
    return true;
}

int CMDKglTF::GetMaterialCount() const
{
    return (m_pData != NULL) ? (int)m_pData->materials.size() : 0;
}

bool CMDKglTF::GetMaterial(int nIndex, MDKglTFMaterial* pMaterial) const
{
    if (pMaterial == NULL || nIndex < 0 || nIndex >= GetMaterialCount())
    {
        return false;
    }

    const MDKglTFData::Material& src = m_pData->materials[nIndex];
    *pMaterial = src.material;
    pMaterial->pszName = src.name.c_str();
    return true;
}

int CMDKglTF::GetMeshCount() const
{
    return (m_pData != NULL) ? (int)m_pData->meshes.size() : 0;
}

bool CMDKglTF::GetMesh(int nIndex, MDKglTFMesh* pMesh) const
{
    if (pMesh == NULL || nIndex < 0 || nIndex >= GetMeshCount())
    {
        return false;
    }

    const MDKglTFData::Mesh& src = m_pData->meshes[nIndex];
    pMesh->pszName = src.name.c_str();
    pMesh->nPrimitiveCount = (unsigned int)src.views.size();
    pMesh->pPrimitives = src.views.empty() ? NULL : src.views.data();
    return true;
}

int CMDKglTF::GetNodeCount() const
{
    return (m_pData != NULL) ? (int)m_pData->nodes.size() : 0;
}

bool CMDKglTF::GetNode(int nIndex, MDKglTFNode* pNode) const
{
    if (pNode == NULL || nIndex < 0 || nIndex >= GetNodeCount())
    {
        return false;
    }

    *pNode = m_pData->nodes[nIndex].view;
    return true;
}

int CMDKglTF::GetRootNodeCount() const
{
    return (m_pData != NULL) ? (int)m_pData->rootNodes.size() : 0;
}

int CMDKglTF::GetRootNode(int nIndex) const
{
    if (nIndex < 0 || nIndex >= GetRootNodeCount())
    {
        return -1;
    }

    return m_pData->rootNodes[nIndex];
}

int CMDKglTF::GetVertexDataCount() const
{
    return (m_pData != NULL) ? (int)m_pData->vertexData.size() : 0;
}

bool CMDKglTF::GetVertexData(int nIndex, MDKglTFVertexData* pVertexData) const
{
    if (pVertexData == NULL || nIndex < 0 || nIndex >= GetVertexDataCount())
    {
        return false;
    }

    *pVertexData = m_pData->vertexData[nIndex].view;
    return true;
}

int CMDKglTF::GetTextureCount() const
{
    return (m_pData != NULL) ? (int)m_pData->textures.size() : 0;
}

bool CMDKglTF::GetTexture(int nIndex, MDKglTFTexture* pTexture) const
{
    if (pTexture == NULL || nIndex < 0 || nIndex >= GetTextureCount())
    {
        return false;
    }

    *pTexture = m_pData->textures[nIndex];
    return true;
}

int CMDKglTF::GetImageCount() const
{
    return (m_pData != NULL) ? (int)m_pData->images.size() : 0;
}

bool CMDKglTF::GetImage(int nIndex, MDKglTFImage* pImage) const
{
    if (pImage == NULL || nIndex < 0 || nIndex >= GetImageCount())
    {
        return false;
    }

    *pImage = m_pData->images[nIndex].view;
    return true;
}

int CMDKglTF::GetSkinCount() const
{
    return (m_pData != NULL) ? (int)m_pData->skins.size() : 0;
}

bool CMDKglTF::GetSkin(int nIndex, MDKglTFSkin* pSkin) const
{
    if (pSkin == NULL || nIndex < 0 || nIndex >= GetSkinCount())
    {
        return false;
    }

    *pSkin = m_pData->skins[nIndex].view;
    return true;
}

int CMDKglTF::GetAnimationCount() const
{
    return (m_pData != NULL) ? (int)m_pData->animations.size() : 0;
}

bool CMDKglTF::GetAnimation(int nIndex, MDKglTFAnimation* pAnimation) const
{
    if (pAnimation == NULL || nIndex < 0 || nIndex >= GetAnimationCount())
    {
        return false;
    }

    *pAnimation = m_pData->animations[nIndex].view;
    return true;
}

bool CMDKglTF::ApplyAnimation(int nAnimation, float fTime)
{
    if (nAnimation < 0 || nAnimation >= GetAnimationCount())
    {
        return false;
    }

    // 別のアニメーションに切り替えたら、前のアニメーションが動かしたノードを元に戻す
    if (m_pData->nAppliedAnimation >= 0 && m_pData->nAppliedAnimation != nAnimation)
    {
        m_pData->ResetAnimatedNodes(m_pData->nAppliedAnimation);
    }
    m_pData->nAppliedAnimation = nAnimation;

    // channel ごとに、動かすノードの translation, rotation, scale のどれかに時刻 fTime の値を入れる
    const MDKglTFData::Animation& animation = m_pData->animations[nAnimation];
    std::vector<int> changed;
    changed.reserve(animation.channels.size());
    for (const MDKglTFAnimationChannel& channel : animation.channels)
    {
        MDKglTFData::Node& node = m_pData->nodes[channel.nNode];
        if (node.bMatrix)
        {
            continue;   // (ReadAnimations で TRS に分解するので、ここには来ない)
        }
        const MDKglTFAnimationSampler& sampler = animation.samplerViews[channel.nSampler];
        switch (channel.path)
        {
        case MDKGLTF_PATH_TRANSLATION:
            SampleAnimation(sampler, fTime, false, node.view.translation);
            break;
        case MDKGLTF_PATH_ROTATION:
            SampleAnimation(sampler, fTime, true, node.view.rotation);
            break;
        case MDKGLTF_PATH_SCALE:
            SampleAnimation(sampler, fTime, false, node.view.scale);
            break;
        default:
            continue;   // weights (モーフ) は未対応
        }
        changed.push_back(channel.nNode);
    }

    // 1 つのノードに複数の channel があるので、全部入れてから行列を作る
    std::sort(changed.begin(), changed.end());
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    for (int nNode : changed)
    {
        MDKglTFNode& view = m_pData->nodes[nNode].view;
        MakeMatrixFromTRS(view.translation, view.rotation, view.scale, view.localMatrix);
    }
    m_pData->UpdateWorldMatrices(changed);
    return true;
}

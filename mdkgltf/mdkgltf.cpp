#include "pch.h"
#include "framework.h"
#include <GLTFSDK/GLTF.h>
#include <GLTFSDK/GLTFResourceReader.h>
#include <GLTFSDK/GLBResourceReader.h>
#include <GLTFSDK/Deserialize.h>
#include <GLTFSDK/MeshPrimitiveUtils.h>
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
        MDKglTFNode view;                       // 呼び出し側に返す形
    };

    std::vector<Node> nodes;
    std::vector<int> rootNodes;                 // シーンのルートノード

    struct Image
    {
        std::string name;
        std::string uri;
        std::vector<unsigned char> pixels;      // ミップマップのレベル 0, 1, ... (読めなかったら空)
        MDKglTFImage view;                      // 呼び出し側に返す形
    };

    std::vector<MDKglTFTexture> textures;
    std::vector<Image> images;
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

    // Draco の属性を float の配列にする (正規化された整数は 0～1 / -1～1 になる)。
    // Draco に含まれない属性は空のままにする
    void ReadDracoAttribute(const draco::Mesh& mesh, const DracoPrimitive& draco, const char* pszName, int nComponents, std::vector<float>& values)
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
            if (!pAttribute->ConvertValue<float>(pAttribute->mapped_index(i), (int8_t)nComponents, &values[(size_t)i.value() * nComponents]))
            {
                throw GLTFException(std::string("KHR_draco_mesh_compression: cannot convert attribute ") + pszName);
            }
        }
    }

    // KHR_draco_mesh_compression の bufferView を展開して、頂点 (POSITION, NORMAL, TEXCOORD_0) と三角形リストのインデックスを取り出す。
    // 頂点の順番は Draco が決めるので、元の accessor の順番とは限らない (インデックスはこの頂点を指す)
    void DecodeDracoPrimitive(const Document& document, const GLTFResourceReader& reader, const DracoPrimitive& draco,
        std::vector<float>& positions, std::vector<float>& normals, std::vector<float>& texCoords, std::vector<unsigned int>& indices)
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
}

CMDKglTF* CMDKglTF::GetInstance()
{
    static CMDKglTF instance;
    return &instance;
}

CMDKglTF::CMDKglTF()
    : m_pData(NULL)
{
    return;
}

CMDKglTF::~CMDKglTF()
{
    delete m_pData;
    m_pData = NULL;
    return;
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
    fs::path pathFileExt = pathFile.extension();

    std::string manifest;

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

    // 前のデータを捨てて、マテリアルとメッシュを読み出す
    delete m_pData;
    m_pData = NULL;
    MDKglTFData* pData = new MDKglTFData();

    try
    {
        pData->materials.resize(document.materials.Size());
        for (size_t i = 0; i < document.materials.Size(); i++)
        {
            const Material& src = document.materials[i];
            MDKglTFData::Material& dst = pData->materials[i];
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

        // POSITION, NORMAL, TEXCOORD_0 の accessor ID の組み合わせ -> vertexData のインデックス
        std::map<std::tuple<std::string, std::string, std::string>, int> vertexDataMap;
        // indices の accessor ID (なければ POSITION の accessor ID), モード -> indexData のインデックス
        std::map<std::tuple<std::string, std::string, int>, int> indexDataMap;
        // KHR_draco_mesh_compression の bufferView ID -> vertexData と indexData のインデックス
        std::map<std::string, std::pair<int, int>> dracoDataMap;

        pData->meshes.resize(document.meshes.Size());
        for (size_t i = 0; i < document.meshes.Size(); i++)
        {
            const Mesh& src = document.meshes[i];
            MDKglTFData::Mesh& dst = pData->meshes[i];
            dst.name = src.name;
            dst.primitives.resize(src.primitives.size());

            for (size_t j = 0; j < src.primitives.size(); j++)
            {
                const MeshPrimitive& primitive = src.primitives[j];
                MDKglTFData::Primitive& data = dst.primitives[j];
                data.nMaterial = GetIndexFromId(document.materials, primitive.materialId);

                // Draco で圧縮された primitive は、accessor ではなく拡張の bufferView から頂点とインデックスを一緒に取り出す
                DracoPrimitive draco;
                if (GetDracoPrimitive(document, primitive, draco))
                {
                    auto itDraco = dracoDataMap.find(draco.bufferViewId);
                    if (itDraco != dracoDataMap.end())
                    {
                        data.nVertexData = itDraco->second.first;
                        data.nIndexData = itDraco->second.second;
                        continue;
                    }

                    MDKglTFData::VertexData vertex;
                    std::vector<unsigned int> indices;
                    DecodeDracoPrimitive(document, *resourceReader, draco, vertex.positions, vertex.normals, vertex.texCoords, indices);

                    data.nVertexData = (int)pData->vertexData.size();
                    pData->vertexData.push_back(std::move(vertex));

                    // 面があれば三角形リスト (Draco は三角形と点群だけを扱う)
                    data.nIndexData = -1;
                    if (!indices.empty() && (primitive.mode == MESH_TRIANGLES || primitive.mode == MESH_TRIANGLE_STRIP || primitive.mode == MESH_TRIANGLE_FAN))
                    {
                        data.nIndexData = (int)pData->indexData.size();
                        pData->indexData.push_back(std::move(indices));
                    }
                    dracoDataMap[draco.bufferViewId] = std::make_pair(data.nVertexData, data.nIndexData);
                    continue;
                }

                std::string positionId = primitive.GetAttributeAccessorId(ACCESSOR_POSITION);
                std::string normalId;
                std::string texCoordId;
                primitive.TryGetAttributeAccessorId(ACCESSOR_NORMAL, normalId);
                primitive.TryGetAttributeAccessorId(ACCESSOR_TEXCOORD_0, texCoordId);

                auto key = std::make_tuple(positionId, normalId, texCoordId);
                auto it = vertexDataMap.find(key);
                if (it != vertexDataMap.end())
                {
                    // 前の primitive と同じ頂点データ
                    data.nVertexData = it->second;
                }
                else
                {
                    MDKglTFData::VertexData vertex;
                    vertex.positions = MeshPrimitiveUtils::GetPositions(document, *resourceReader, document.accessors.Get(positionId));
                    if (!normalId.empty())
                    {
                        vertex.normals = MeshPrimitiveUtils::GetNormals(document, *resourceReader, document.accessors.Get(normalId));
                    }
                    if (!texCoordId.empty())
                    {
                        vertex.texCoords = MeshPrimitiveUtils::GetTexCoords(document, *resourceReader, document.accessors.Get(texCoordId));
                    }
                    data.nVertexData = (int)pData->vertexData.size();
                    pData->vertexData.push_back(std::move(vertex));
                    vertexDataMap[key] = data.nVertexData;
                }

                data.nIndexData = -1;
                if (primitive.mode == MESH_TRIANGLES || primitive.mode == MESH_TRIANGLE_STRIP || primitive.mode == MESH_TRIANGLE_FAN)
                {
                    // 同じ indices の accessor (インデックスがなければ同じ POSITION の accessor) とモードなら同じ三角形リストになる
                    auto indexKey = std::make_tuple(primitive.indicesAccessorId, primitive.indicesAccessorId.empty() ? positionId : std::string(),
                        (int)primitive.mode);
                    auto itIndex = indexDataMap.find(indexKey);
                    if (itIndex != indexDataMap.end())
                    {
                        data.nIndexData = itIndex->second;
                    }
                    else
                    {
                        // インデックスがない場合は 0, 1, 2, ... を作ってくれる
                        std::vector<uint32_t> indices = MeshPrimitiveUtils::GetTriangulatedIndices32(document, *resourceReader, primitive);
                        data.nIndexData = (int)pData->indexData.size();
                        pData->indexData.emplace_back(indices.begin(), indices.end());
                        indexDataMap[indexKey] = data.nIndexData;
                    }
                }
            }
        }

        // 配列のサイズが決まってからポインタを取る
        for (MDKglTFData::VertexData& vertex : pData->vertexData)
        {
            vertex.view.nVertexCount = (unsigned int)(vertex.positions.size() / 3);
            vertex.view.pPositions = vertex.positions.empty() ? NULL : vertex.positions.data();
            vertex.view.pNormals = vertex.normals.empty() ? NULL : vertex.normals.data();
            vertex.view.pTexCoords = vertex.texCoords.empty() ? NULL : vertex.texCoords.data();
        }
        for (MDKglTFData::Mesh& mesh : pData->meshes)
        {
            mesh.views.resize(mesh.primitives.size());
            for (size_t j = 0; j < mesh.primitives.size(); j++)
            {
                const MDKglTFData::Primitive& data = mesh.primitives[j];
                const MDKglTFVertexData& vertex = pData->vertexData[data.nVertexData].view;
                MDKglTFPrimitive& view = mesh.views[j];
                view.nVertexData = data.nVertexData;
                view.nVertexCount = vertex.nVertexCount;
                view.pPositions = vertex.pPositions;
                view.pNormals = vertex.pNormals;
                view.pTexCoords = vertex.pTexCoords;
                view.nIndexCount = 0;
                view.pIndices = NULL;
                view.nIndexData = -1;
                if (data.nIndexData >= 0 && !pData->indexData[data.nIndexData].empty())
                {
                    const std::vector<unsigned int>& indices = pData->indexData[data.nIndexData];
                    view.nIndexCount = (unsigned int)indices.size();
                    view.pIndices = indices.data();
                    view.nIndexData = data.nIndexData;
                }
                view.nMaterial = data.nMaterial;
            }
        }

        // ノード
        pData->nodes.resize(document.nodes.Size());
        for (size_t i = 0; i < document.nodes.Size(); i++)
        {
            const Node& src = document.nodes[i];
            MDKglTFData::Node& dst = pData->nodes[i];
            MDKglTFNode& view = dst.view;
            dst.name = src.name;

            view.nParent = -1;
            view.nMesh = GetIndexFromId(document.meshes, src.meshId);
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

            // matrix と TRS はどちらか一方だけが指定される
            if (src.GetTransformationType() == TRANSFORMATION_MATRIX)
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
        }
        for (size_t i = 0; i < pData->nodes.size(); i++)
        {
            MDKglTFData::Node& node = pData->nodes[i];
            for (int nChild : node.children)
            {
                pData->nodes[nChild].view.nParent = (int)i;
            }
            node.view.pszName = node.name.c_str();
            node.view.nChildCount = (unsigned int)node.children.size();
            node.view.pChildren = node.children.empty() ? NULL : node.children.data();
            node.view.nLodCount = (unsigned int)node.lods.size();
            node.view.pLods = node.lods.empty() ? NULL : node.lods.data();
            node.view.nScreenCoverageCount = (unsigned int)node.screenCoverages.size();
            node.view.pScreenCoverages = node.screenCoverages.empty() ? NULL : node.screenCoverages.data();
        }

        // ルートノード : デフォルトのシーン、なければ最初のシーン、シーンがなければ親のないノード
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
                    pData->rootNodes.push_back(nNode);
                }
            }
        }
        else
        {
            for (size_t i = 0; i < pData->nodes.size(); i++)
            {
                if (pData->nodes[i].view.nParent < 0)
                {
                    pData->rootNodes.push_back((int)i);
                }
            }
        }

        // ワールド行列 : 親のないノードから順に 親のワールド行列 * ローカル行列
        std::vector<bool> visited(pData->nodes.size(), false);
        auto propagate = [pData, &visited](std::vector<int>& stack)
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
                const MDKglTFData::Node& node = pData->nodes[nNode];
                for (int nChild : node.children)
                {
                    MDKglTFNode& child = pData->nodes[nChild].view;
                    MultiplyMatrix(node.view.worldMatrix, child.localMatrix, child.worldMatrix);
                    stack.push_back(nChild);
                }
            }
        };
        std::vector<int> stack;
        for (size_t i = 0; i < pData->nodes.size(); i++)
        {
            if (pData->nodes[i].view.nParent < 0)
            {
                memcpy(pData->nodes[i].view.worldMatrix, pData->nodes[i].view.localMatrix, sizeof(float) * 16);
                stack.push_back((int)i);
            }
        }
        propagate(stack);

        // MSFT_lod : 親のない LOD ノードは、元のノードの親の下に置いたときのワールド行列にし、子孫も計算し直す
        for (size_t i = 0; i < pData->nodes.size(); i++)
        {
            const MDKglTFData::Node& node = pData->nodes[i];
            if (node.view.nParent < 0)
            {
                continue;   // 元のノードがルートなら、LOD ノードもルートのまま (ワールド行列 = ローカル行列)
            }
            const MDKglTFNode& parent = pData->nodes[node.view.nParent].view;
            for (int nLod : node.lods)
            {
                MDKglTFNode& lod = pData->nodes[nLod].view;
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
                    for (int nChild : pData->nodes[n].children)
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

        for (size_t i = 0; i < pData->nodes.size(); i++)
        {
            if (!visited[i])
            {
                SetIdentity(pData->nodes[i].view.worldMatrix);
            }
        }

        // テクスチャとサンプラー
        pData->textures.resize(document.textures.Size());
        for (size_t i = 0; i < document.textures.Size(); i++)
        {
            const Texture& src = document.textures[i];
            MDKglTFTexture& dst = pData->textures[i];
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

        // 画像 (uri のファイル、data URI、bufferView)。読めない画像があっても、ほかのデータは使えるので続ける
        pData->images.resize(document.images.Size());
        for (size_t i = 0; i < document.images.Size(); i++)
        {
            const Image& src = document.images[i];
            MDKglTFData::Image& dst = pData->images[i];
            dst.name = src.name;
            dst.uri = (src.uri.compare(0, 5, "data:") == 0) ? std::string() : src.uri;

            DecodedImage decoded;
            try
            {
                std::vector<uint8_t> data = resourceReader->ReadBinaryData(document, src);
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

    } catch (const std::exception&) {
        delete pData;   // GLTFException のほか、uri のファイルが開けないとき (std::runtime_error) も
        return false;
    }

    m_pData = pData;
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

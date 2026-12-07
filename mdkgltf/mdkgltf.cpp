#include "pch.h"
#include "framework.h"
#include <GLTFSDK/GLTF.h>
#include <GLTFSDK/GLTFResourceReader.h>
#include <GLTFSDK/GLBResourceReader.h>
#include <GLTFSDK/Deserialize.h>
#include <GLTFSDK/MeshPrimitiveUtils.h>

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

#include <cassert>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <tuple>
#include <vector>

#include "mdkgltf.h"

using namespace Microsoft::glTF;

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

        return LoadModel(path);

    } catch (const std::runtime_error&) {

        return false;
    }

    return true;
}

bool CMDKglTF::LoadModel(const fs::path& path)
{
    // Pass the absolute path, without the filename, to the stream reader
    auto streamReader = std::make_unique<StreamReader>(path.parent_path());

    fs::path pathFile = path.filename();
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
                data.nMaterial = GetIndexFromId(document.materials, primitive.materialId);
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

    } catch (const GLTFException&) {
        delete pData;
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

#include "pch.h"
#include "MDKCamera.h"
#include <glm/gtc/matrix_transform.hpp>
#include <algorithm>
#include <math.h>

CMDKCamera::CMDKCamera()
    : m_ViewMatrix(1.0f)
    , m_ProjectionMatrix(1.0f)
    // 初期の視点は (4,3,-3)。注視点 (0,0,0) への向き (-4,-3,3) を角度に直す
    , m_fHorizontalAngle(atan2f(-4.0f, 3.0f))
    , m_fVerticalAngle(asinf(-3.0f / sqrtf(34.0f)))
    , m_fDistance(sqrtf(34.0f))
    , m_target(0.0f, 0.0f, 0.0f)
    , m_fMinDistance(2.0f)      // 立方体の中に入らない距離
    , m_fMaxDistance(50.0f)
    , m_sceneCenter(0.0f, 0.0f, 0.0f)
    , m_fSceneRadius(0.0f)
    , m_fFoV(45.0f)
    , m_fMouseSpeed(0.002f)
    , m_nPrevX(0)
    , m_nPrevY(0)
    , m_nViewWidth(0)
    , m_nViewHeight(0)
{
    UpdateMatrices();
}

void CMDKCamera::SetViewSize(int nWidth, int nHeight)
{
    if (nWidth <= 0 || nHeight <= 0)
    {
        return; // 最小化中
    }
    m_nViewWidth = nWidth;
    m_nViewHeight = nHeight;
    UpdateMatrices();
}

void CMDKCamera::UpdateMatrices()
{
    glm::vec3 direction(
        cosf(m_fVerticalAngle) * sinf(m_fHorizontalAngle),
        sinf(m_fVerticalAngle),
        cosf(m_fVerticalAngle) * cosf(m_fHorizontalAngle)
    );
    glm::vec3 right(
        sinf(m_fHorizontalAngle - 3.14f / 2.0f),
        0.0f,
        cosf(m_fHorizontalAngle - 3.14f / 2.0f)
    );
    glm::vec3 up = glm::cross(right, direction);

    glm::vec3 dist = direction * m_fDistance;
    m_ViewMatrix = glm::lookAt(m_target - dist, m_target, up);

    // 表示範囲は 0.1 - 100。モデルがはみ出すときは、どこから見ても全体が入るように広げる。
    // モデルの外から見るときは、深度の精度が落ちないように近クリップ面をモデルの手前まで離す
    float fNear = (std::min)(0.1f, m_fDistance * 0.1f);
    float fFar = 100.0f;
    if (m_fSceneRadius > 0.0f)
    {
        float fCenterDistance = glm::length(m_sceneCenter - (m_target - dist));
        fNear = (std::max)(fNear, (fCenterDistance - m_fSceneRadius) * 0.9f);
        fFar = (std::max)(fFar, (fCenterDistance + m_fSceneRadius) * 1.1f);
    }

    // Vulkan は深度が 0..1 で、Y 軸が下向き
    float fAspect = (m_nViewHeight > 0) ? (float)m_nViewWidth / (float)m_nViewHeight : 4.0f / 3.0f;
    m_ProjectionMatrix = glm::perspectiveRH_ZO(glm::radians(m_fFoV), fAspect, fNear, fFar);
    m_ProjectionMatrix[1][1] *= -1.0f;
}

void CMDKCamera::FitToBounds(const glm::vec3& vMin, const glm::vec3& vMax)
{
    glm::vec3 center = (vMin + vMax) * 0.5f;
    float fRadius = glm::length(vMax - center);
    if (!(fRadius > 0.0f))
    {
        return;
    }

    // AABB の 8 つの角が視野に入る距離。カメラ座標では z が手前向きなので、角の奥行きは 距離 - z
    float fTanY = tanf(glm::radians(m_fFoV) * 0.5f);
    float fTanX = fTanY * ((m_nViewHeight > 0) ? (float)m_nViewWidth / (float)m_nViewHeight : 4.0f / 3.0f);
    glm::mat3 rotation(m_ViewMatrix);
    float fDistance = 0.0f;
    for (int i = 0; i < 8; i++)
    {
        glm::vec3 corner((i & 1) ? vMax.x : vMin.x, (i & 2) ? vMax.y : vMin.y, (i & 4) ? vMax.z : vMin.z);
        glm::vec3 p = rotation * (corner - center);
        fDistance = (std::max)(fDistance, p.z + (std::max)(fabsf(p.x) / fTanX, fabsf(p.y) / fTanY));
    }

    m_target = center;
    m_fDistance = fDistance * 1.05f;    // 少し余白を付ける
    m_fMinDistance = (std::min)(2.0f, fRadius * 0.01f);
    m_fMaxDistance = (std::max)(50.0f, m_fDistance * 3.0f);
    m_sceneCenter = center;
    m_fSceneRadius = fRadius;
    UpdateMatrices();
}

void CMDKCamera::BeginDrag(int nX, int nY)
{
    m_nPrevX = nX;
    m_nPrevY = nY;
}

void CMDKCamera::Rotate(int nX, int nY)
{
    m_fHorizontalAngle += m_fMouseSpeed * float(m_nPrevX - nX);
    m_fVerticalAngle += m_fMouseSpeed * float(m_nPrevY - nY);
    UpdateMatrices();

    m_nPrevX = nX;
    m_nPrevY = nY;
}

// 注視点を画面の左右・上下方向に動かす。注視点の位置にあるものがマウスと一緒に動くように、
// 1 ピクセルあたりの移動量を 注視点の距離での画面の高さ / ウィンドウの高さ にする
void CMDKCamera::Pan(int nX, int nY)
{
    if (m_nViewHeight == 0)
    {
        return;
    }

    float fWorldPerPixel = 2.0f * m_fDistance * tanf(glm::radians(m_fFoV) * 0.5f) / (float)m_nViewHeight;
    float dx = (float)(nX - m_nPrevX) * fWorldPerPixel;
    float dy = (float)(nY - m_nPrevY) * fWorldPerPixel;

    // ビュー行列の 1 行目と 2 行目が、ワールド座標での画面の右方向と上方向
    glm::vec3 right(m_ViewMatrix[0][0], m_ViewMatrix[1][0], m_ViewMatrix[2][0]);
    glm::vec3 up(m_ViewMatrix[0][1], m_ViewMatrix[1][1], m_ViewMatrix[2][1]);

    // 右にドラッグすると物が右に動く (注視点は左に動く)。画面の Y は下向き
    m_target += -right * dx + up * dy;
    UpdateMatrices();

    m_nPrevX = nX;
    m_nPrevY = nY;
}

void CMDKCamera::Zoom(int nWheelDelta)
{
    // 奥に回すと近づき、手前に回すと遠ざかる (1 ノッチで 10%)。視野角は変えない
    m_fDistance *= powf(0.9f, (float)nWheelDelta / WHEEL_DELTA);
    m_fDistance = (std::max)(m_fMinDistance, (std::min)(m_fMaxDistance, m_fDistance));
    UpdateMatrices();
}

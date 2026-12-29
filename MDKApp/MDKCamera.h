#pragma once

#include <glm/glm.hpp>

// マウスによる視点の操作 (mdkobo の CMDKView と同じ操作)
//   左ドラッグ : 注視点の周りを回る
//   中ドラッグ : 注視点を画面の左右・上下に動かす
//   ホイール   : 注視点に近づく / 遠ざかる
class CMDKCamera
{
public:
    CMDKCamera();

    // 描画先 (3D の子ウィンドウ) のクライアント領域の大きさ。0 (最小化中) なら何もしない
    void SetViewSize(int nWidth, int nHeight);
    // モデル全体 (ワールド座標の AABB) が画面に入るように、注視点と距離を決める (視線の向きは変えない)
    void FitToBounds(const glm::vec3& vMin, const glm::vec3& vMax);

    void BeginDrag(int nX, int nY);         // ボタンを押した位置を覚える
    void Rotate(int nX, int nY);            // 左ドラッグ
    void Pan(int nX, int nY);               // 中ドラッグ
    void Zoom(int nWheelDelta);             // ホイール (WM_MOUSEWHEEL の回転量)

    const glm::mat4& GetViewMatrix() const { return m_ViewMatrix; }
    const glm::mat4& GetProjectionMatrix() const { return m_ProjectionMatrix; }

private:
    void UpdateMatrices();

    glm::mat4 m_ViewMatrix;
    glm::mat4 m_ProjectionMatrix;
    float m_fHorizontalAngle;
    float m_fVerticalAngle;
    float m_fDistance;          // 視点から注視点までの距離
    glm::vec3 m_target;         // 注視点
    float m_fMinDistance;       // ホイールで動かせる m_fDistance の範囲
    float m_fMaxDistance;
    glm::vec3 m_sceneCenter;    // モデル全体を囲む球 (クリップ面の位置を決める。半径 0 は未設定)
    float m_fSceneRadius;
    float m_fFoV;               // 縦の視野角 (度)
    float m_fMouseSpeed;        // 1 ピクセルあたりの回転 (ラジアン)
    int m_nPrevX;
    int m_nPrevY;
    int m_nViewWidth;
    int m_nViewHeight;
};

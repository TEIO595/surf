#define NOMINMAX
#include <graphics.h>
#include <gdiplus.h>
#include <vector>
#include <deque>
#include <ctime>
#include <algorithm>
#include <string>
#include <cmath>
#include <mmsystem.h>
#include <iostream>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "msimg32.lib")

using namespace Gdiplus;

// --- 基础配置 ---
const int WINDOW_WIDTH = 1280;
const int WINDOW_HEIGHT = 960;
const int GRID_SIZE = 60;

// --- 车道系统配置 ---
const int LANE_COUNT = 5;
const int LANE_WIDTH = WINDOW_WIDTH / LANE_COUNT;

enum GameState { MENU, PLAYING, GAMEOVER, WON };
long long lastHeartMilestone = 0;
const long long WIN_DISTANCE = 2000; 
GameState currentState = MENU;

// --- 队列优化相关 ---
struct QueuedObject {
    float x;
    long long spawnDistance;
    int imgIndex;
};

// --- 对象结构 ---
struct DynamicObject {
    float x, y;
    int imgIndex;
    bool active;
};

// --- 像素碰撞掩码 ---
struct CollisionMask {
    int width = 0, height = 0;
    std::vector<bool> bits;
    void build(IMAGE* img) {
        if (!img) return;
        width = img->getwidth(); height = img->getheight();
        bits.assign(width * height, false);
        DWORD* ptr = GetImageBuffer(img);
        for (int i = 0; i < width * height; i++) {
            bits[i] = ((ptr[i] >> 24) & 0xFF) > 80;
        }
    }
    static bool check(int x1, int y1, const CollisionMask& m1, int x2, int y2, const CollisionMask& m2) {
        int left = std::max(x1, x2), top = std::max(y1, y2);
        int right = std::min(x1 + m1.width, x2 + m2.width), bottom = std::min(y1 + m1.height, y2 + m2.height);
        if (left < right && top < bottom) {
            for (int y = top; y < bottom; y++) {
                for (int x = left; x < right; x++) {
                    if (m1.bits[(y - y1) * m1.width + (x - x1)] && m2.bits[(y - y2) * m2.width + (x - x2)]) return true;
                }
            }
        }
        return false;
    }
};

struct { float x, y, vx; int invincibility; bool inPosition; } player;
struct { float x, y; bool active; float speedMult; long long nextRespawnDist; bool isStunned; DWORD stunStartTime; } siren;

// --- 全局资源与变量 ---
ULONG_PTR gdiplusToken;
IMAGE imgBackground, imgPlayer, imgPlayerLeft, imgPlayerRight, imgSiren;
std::vector<IMAGE*> imgObstacles;
std::vector<CollisionMask> maskObstacles;
CollisionMask maskPlayer, maskSiren;

std::deque<QueuedObject> obstacleDeque;
std::vector<DynamicObject> activeObjects;
std::vector<DynamicObject> objectPool;
long long distanceTraveled = 0;
long long lastGenDistance = 0; 

const int SLIDER_X = 1000, SLIDER_Y = 40, SLIDER_W = 200, SLIDER_H = 10;
int masterVolume = 500;
float scrollSpeed = 10.0f;
float boostMultiplier = 1.0f;
int currentLives =5;

// --- 辅助绘图 ---
void drawAlpha(int x, int y, IMAGE* srcImg) {
    HDC dstDC = GetImageHDC(NULL);
    HDC srcDC = GetImageHDC(srcImg);
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    AlphaBlend(dstDC, x, y, srcImg->getwidth(), srcImg->getheight(), srcDC, 0, 0, srcImg->getwidth(), srcImg->getheight(), bf);
}

void Shuffle(std::vector<int>& vec) {
    for (size_t i = 0; i < vec.size(); i++) {
        int r = rand() % vec.size();
        std::swap(vec[i], vec[r]);
    }
}

// --- 资源加载 ---
void LoadResources() {
    loadimage(&imgBackground, _T("./assets/background.png"), WINDOW_WIDTH, WINDOW_HEIGHT);
    loadimage(&imgPlayer, _T("./assets/player.png"), 108, 108);
    loadimage(&imgPlayerLeft, _T("./assets/player_left.png"), 108, 108);
    loadimage(&imgPlayerRight, _T("./assets/player_right.png"), 108, 108);
    loadimage(&imgSiren, _T("./assets/kraken.png"), 256, 128);

    maskPlayer.build(&imgPlayer);
    maskSiren.build(&imgSiren);

    static const TCHAR* obsPaths[] = {
        _T("./assets/obstacle01.png"), _T("./assets/obstacle02.png"),
        _T("./assets/obstacle03.png"), _T("./assets/obstacle04.png"),
        _T("./assets/obstacle05.png")
    };

    for (int i = 0; i < 5; i++) {
        IMAGE* img = new IMAGE();
        loadimage(img, obsPaths[i]);
        imgObstacles.push_back(img);
        CollisionMask m; m.build(img);
        maskObstacles.push_back(m);
    }

    mciSendString(_T("open ./assets/bgm.mp3 alias bgm"), NULL, 0, NULL);
    mciSendString(_T("open ./assets/start.mp3 alias start"), NULL, 0, NULL);
    mciSendString(_T("open ./assets/end.mp3 alias end"), NULL, 0, NULL);
    mciSendString(_T("open ./assets/hit.mp3 alias hit"), NULL, 0, NULL);
    mciSendString(_T("open ./assets/won.mp3 alias won"), NULL, 0, NULL);
    mciSendString(_T("open ./assets/gain.mp3 alias gain"), NULL, 0, NULL);
}

void SetVolume(int volume) {
    TCHAR cmd[64];
    _stprintf_s(cmd, _T("setaudio bgm volume to %d"), volume);
    mciSendString(cmd, NULL, 0, NULL);
}

// --- 海妖 AI：基于射线避障 ---

void UpdateSirenAI() {
    if (!siren.active) return;
    float currentTotalSpeed = scrollSpeed * boostMultiplier;

    if (siren.isStunned) {
        siren.y -= currentTotalSpeed;
        if (player.y - (siren.y + 64) > 2000) {
            siren.active = false; siren.isStunned = false;
            siren.nextRespawnDist = distanceTraveled + 3500;
            return;
        }
        if (GetTickCount() - siren.stunStartTime > 1500) siren.isStunned = false;
        else return;
    }

    // 避障逻辑
    float sirenCenterX = siren.x + 128;
    float sirenCenterY = siren.y + 64;
    float pushX = 0;
    float lookAheadDist = 250;

    for (const auto& obj : activeObjects) {
        if (!obj.active) continue;
        float objCenterX = obj.x + 30;
        float objCenterY = obj.y + 30;
        float distY = objCenterY - sirenCenterY;

        if (distY > 0 && distY < lookAheadDist) {
            float distX = objCenterX - sirenCenterX;
            if (abs(distX) < 130) {
                float force = (1.0f - (distY / lookAheadDist)) * 8.0f;
                pushX += (distX > 0) ? -force : force;
            }
        }
    }

    // 追踪玩家
    float driftSpeedX = (sirenCenterX < player.x + 54) ? 2.5f : -2.5f;
    siren.x += (driftSpeedX + pushX);

    // 纵向维持
    float targetY = player.y - 180.0f;
    siren.y += (siren.y < targetY) ? 1.5f : 1.0f;

    // 边界与物理检测
    siren.x = std::max(-50.0f, std::min(siren.x, (float)WINDOW_WIDTH - 200));

    RECT sirenRect = { (long)siren.x + 60, (long)siren.y + 30, (long)siren.x + 196, (long)siren.y + 100 };
    for (const auto& obj : activeObjects) {
        if (!obj.active) continue;
        RECT objRect = { (long)obj.x + 5, (long)obj.y + 5, (long)obj.x + 55, (long)obj.y + 55 };
        RECT temp;
        if (IntersectRect(&temp, &sirenRect, &objRect)) {
            siren.isStunned = true; siren.stunStartTime = GetTickCount();
            return;
        }
    }

    if (abs((siren.x + 128) - (player.x + 54)) < 60 && abs((siren.y + 64) - (player.y + 54)) < 40) currentLives = 0;
}

void RefillLevelDeque() {
    long long targetGenDistance = distanceTraveled + 2000;
    if (obstacleDeque.empty() && lastGenDistance < distanceTraveled) lastGenDistance = distanceTraveled + 1500;

    while (lastGenDistance < targetGenDistance) {
        int gap = 400 + (rand() % 200);
        if (distanceTraveled > 10000) gap -= 100;
        lastGenDistance += gap;

        int spawnCount = (rand() % 10 > 5) ? 2 : 1;
        if (distanceTraveled > 15000 && rand() % 10 > 7) spawnCount = 3;

        std::vector<int> lanes = {0, 1, 2, 3, 4};
        Shuffle(lanes);

        for (int i = 0; i < spawnCount; i++) {
            QueuedObject qo;
            qo.imgIndex = rand() % imgObstacles.size();
            int laneCenter = lanes[i] * LANE_WIDTH + LANE_WIDTH / 2;
            qo.x = (float)(laneCenter - imgObstacles[qo.imgIndex]->getwidth() / 2 + (rand() % 40 - 20));
            qo.spawnDistance = lastGenDistance;
            obstacleDeque.push_back(qo);
        }
    }
}

void ResetGame() {
    player = { (float)WINDOW_WIDTH / 2 - 54, -150, 0, 0, false };
    siren = { (float)WINDOW_WIDTH / 2 - 128, -100, false, 0, 0, false, 0 };
    scrollSpeed = 10.0f; currentLives = 5; lastHeartMilestone = 0;
    distanceTraveled = 0; lastGenDistance = 0;
    activeObjects.clear(); obstacleDeque.clear();
    RefillLevelDeque();
    mciSendString(_T("stop end"), NULL, 0, NULL);
    mciSendString(_T("play start from 0"), NULL, 0, NULL);
    mciSendString(_T("play bgm from 0 repeat"), NULL, 0, NULL);
    currentState = PLAYING;
}

void UpdateGame() {
    if (currentLives <= 0) { currentState = GAMEOVER; mciSendString(_T("play end from 0"), NULL, 0, NULL); return; }
    if (distanceTraveled / 30 >= WIN_DISTANCE) { currentState = WON; mciSendString(_T("play won from 0"), NULL, 0, NULL); return; }

    if (distanceTraveled / 30 / 1000 > lastHeartMilestone) {
        lastHeartMilestone = distanceTraveled / 30 / 1000;
        if (currentLives < 10) { currentLives++; mciSendString(_T("play gain from 0"), NULL, 0, NULL); }
    }

    if (!player.inPosition) { player.y += 5.0f; if (player.y >= WINDOW_HEIGHT / 3) player.inPosition = true; }
    
    boostMultiplier = GetAsyncKeyState(VK_LSHIFT) ? 1.7f : 1.0f;
    float currentTotalSpeed = scrollSpeed * boostMultiplier;
    distanceTraveled += (int)currentTotalSpeed;
    scrollSpeed += 0.001f;

    float targetVx = 0;
    float acceleration = 1.2f; // 加速度
    float friction = 0.85f;    // 摩擦力 (越小停得越快)

    if (GetAsyncKeyState(VK_LEFT) || GetAsyncKeyState('A')) {
        targetVx = -15.0f; // 目标最高速度
        player.vx -= acceleration;
    }
    else if (GetAsyncKeyState(VK_RIGHT) || GetAsyncKeyState('D')) {
        targetVx = 15.0f;
        player.vx += acceleration;
    }
    else {
        player.vx *= friction; // 自然减速
    }

    // 限制最高速度
    if (player.vx > 15.0f) player.vx = 15.0f;
    if (player.vx < -15.0f) player.vx = -15.0f;

    player.x = std::max(0.0f, std::min(player.x + player.vx, (float)WINDOW_WIDTH - 108));

    if (!siren.active) {
        if (siren.nextRespawnDist == 0 && distanceTraveled / 30 > 500) siren.active = true;
        else if (siren.nextRespawnDist > 0 && distanceTraveled > siren.nextRespawnDist) {
            siren.active = true; siren.y = -200;
        }
    }
    UpdateSirenAI();
    RefillLevelDeque();

    while (!obstacleDeque.empty() && distanceTraveled >= obstacleDeque.front().spawnDistance) {
        DynamicObject obj = { obstacleDeque.front().x, (float)WINDOW_HEIGHT + 50, obstacleDeque.front().imgIndex, true };
        activeObjects.push_back(obj);
        obstacleDeque.pop_front();
    }

    for (auto it = activeObjects.begin(); it != activeObjects.end(); ) {
        it->y -= currentTotalSpeed;
        if (it->active && player.invincibility <= 0) {
            if (CollisionMask::check((int)player.x, (int)player.y, maskPlayer, (int)it->x, (int)it->y, maskObstacles[it->imgIndex])) {
                mciSendString(_T("play hit from 0"), NULL, 0, NULL);
                it->active = false; currentLives--; player.invincibility = 80; scrollSpeed *= 0.8f;
            }
        }
        if (it->y < -200) it = activeObjects.erase(it); else ++it;
    }
    if (player.invincibility > 0) player.invincibility--;
}

void DrawGame() {
    BeginBatchDraw();
    static float bgY = 0; bgY -= scrollSpeed * boostMultiplier * 0.5f; if (bgY <= -WINDOW_HEIGHT) bgY = 0;
    putimage(0, (int)bgY, &imgBackground); putimage(0, (int)bgY + WINDOW_HEIGHT, &imgBackground);

    for (auto& o : activeObjects) if (o.active) drawAlpha((int)o.x, (int)o.y, imgObstacles[o.imgIndex]);
    if (siren.active) drawAlpha((int)siren.x, (int)siren.y, &imgSiren);

    if (player.invincibility % 6 < 3) {
        IMAGE* curImg = (player.vx < -2.0f) ? &imgPlayerLeft : (player.vx > 2.0f ? &imgPlayerRight : &imgPlayer);
        drawAlpha((int)player.x, (int)player.y, curImg);
    }

    settextcolor(WHITE); settextstyle(30, 0, _T("Impact"));
    TCHAR s[128]; _stprintf_s(s, _T("DISTANCE: %lldm    LIVES: %d"), distanceTraveled / 30, currentLives);
    outtextxy(30, 30, s);
    
    float progress = std::min(1.0f, (float)(distanceTraveled / 30) / WIN_DISTANCE);
    setfillcolor(DARKGRAY); solidrectangle(30, 110, 330, 125);
    setfillcolor(GREEN); solidrectangle(30, 110, 30 + (int)(300 * progress), 125);

    if (currentState == MENU) {
        outtextxy(WINDOW_WIDTH / 2 - 150, WINDOW_HEIGHT / 2 + 50, _T("Press ENTER to Start"));
    }
    else if (currentState == GAMEOVER) {
        outtextxy(WINDOW_WIDTH / 2 - 180, WINDOW_HEIGHT / 2 + 40, _T("GAME OVER - Press ENTER"));
    }
    else if (currentState == WON) {
        setfillcolor(BLACK);
        setlinecolor(WHITE);
        // 绘制一个结算框
        fillrectangle(0, WINDOW_HEIGHT / 2 - 150,
            WINDOW_WIDTH, WINDOW_HEIGHT / 2 + 150);

        setbkmode(TRANSPARENT);
        settextcolor(YELLOW);
        settextstyle(60, 0, _T("Impact"));
        outtextxy(WINDOW_WIDTH / 2 - 110, WINDOW_HEIGHT / 2 - 100, _T("VICTORY!"));

        settextcolor(WHITE);
        settextstyle(30, 0, _T("Impact"));
        _stprintf_s(s, _T("FINAL DISTANCE: %lldm"), distanceTraveled / 30);
        outtextxy(WINDOW_WIDTH / 2 - 140, WINDOW_HEIGHT / 2, s);

        settextstyle(20, 0, _T("微软雅黑"));
        outtextxy(WINDOW_WIDTH / 2 - 120, WINDOW_HEIGHT / 2 + 80, _T("Press ENTER to Play Again"));
    }

    EndBatchDraw();
}

int main() {
    initgraph(WINDOW_WIDTH, WINDOW_HEIGHT);
    GdiplusStartupInput gsi; GdiplusStartup(&gdiplusToken, &gsi, NULL);
    LoadResources(); srand((unsigned)time(NULL));

    while (true) {
        ExMessage msg;
        while (peekmessage(&msg, EM_MOUSE)) {
            if ((msg.message == WM_LBUTTONDOWN || msg.lbutton) && msg.x >= SLIDER_X) {
                masterVolume = (int)(((float)(msg.x - SLIDER_X) / SLIDER_W) * 1000);
                SetVolume(masterVolume);
            }
        }
        if (GetAsyncKeyState(VK_RETURN) && currentState != PLAYING) ResetGame();
        if (currentState == PLAYING) UpdateGame();
        DrawGame();
        if (GetAsyncKeyState(VK_ESCAPE)) break;
        Sleep(8);
    }
    GdiplusShutdown(gdiplusToken); closegraph(); return 0;
}
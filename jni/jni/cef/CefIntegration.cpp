#include "CefIntegration.h"

#include <dlfcn.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../main.h"
#include "../game/game.h"
#include "../game/RW/RenderWare.h"
#include "../net/netgame.h"
#include "../gui/gui.h"

#include "sampcef.h"

extern CGame *pGame;
extern CNetGame *pNetGame;
extern UI *pUI;
extern bool g_bDialogVisible;

namespace {
    struct Api {
        decltype(&sampcef_initialize) initialize = nullptr;
        decltype(&sampcef_shutdown) shutdown = nullptr;
        decltype(&sampcef_connect) connect = nullptr;
        decltype(&sampcef_disconnect) disconnect = nullptr;
        decltype(&sampcef_process) process = nullptr;
        decltype(&sampcef_set_game_state) setGameState = nullptr;
        decltype(&sampcef_set_listener) setListener = nullptr;
        decltype(&sampcef_input_blocked) inputBlocked = nullptr;
        decltype(&sampcef_attached_objects) attachedObjects = nullptr;
        decltype(&sampcef_object_browsers) objectBrowsers = nullptr;
        decltype(&sampcef_browser_texture) browserTexture = nullptr;
        decltype(&sampcef_browser_attach_texture) attachTexture = nullptr;
        decltype(&sampcef_browser_frame) browserFrame = nullptr;
        decltype(&sampcef_on_gl_reset) onGlReset = nullptr;
    };

    struct BrowserTexture {
        RwTexture *texture = nullptr;
        int width = 0;
        int height = 0;
        std::vector<uint8_t> staging;
    };

    struct MaterialSwap {
        RpMaterial *material;
        RwTexture *texture;
        RwSurfaceProperties surfaceProps;
    };

    struct ActiveObjectSwaps {
        uintptr_t entity;
        std::vector<MaterialSwap> swaps;
    };

    struct RenderState {
        std::vector<uint32_t> browsers;
        std::vector<MaterialSwap> *swaps;
    };

    constexpr uintptr_t kFrontEndMenuManagerOffset = 0x98F0F8;
    constexpr uintptr_t kMenuSfxVolumeOffset = 0x32;
    constexpr float kMenuSfxVolumeMax = 64.0f;
    constexpr float kObjectAmbient = 16.0f;
    constexpr int kMaxBrowsersPerObject = 16;

    Api api;
    void *library = nullptr;
    bool ready = false;
    bool inputBlocked = false;
    int lastGameState = -1;
    CNetGame *trackedNetGame = nullptr;

    std::unordered_map<uint32_t, BrowserTexture> textures;
    std::unordered_map<uint32_t, std::string> textureNames;
    std::unordered_map<ENTITY_TYPE *, int32_t> attachedEntities;
    std::vector<int32_t> attachedObjects;
    std::vector<ActiveObjectSwaps> activeObjectSwaps;

    template <typename T>
    bool Bind(T &target, const char *name) {
        target = reinterpret_cast<T>(dlsym(library, name));
        return target != nullptr;
    }

    bool BindAll() {
        return Bind(api.initialize, "sampcef_initialize")
            && Bind(api.shutdown, "sampcef_shutdown")
            && Bind(api.connect, "sampcef_connect")
            && Bind(api.disconnect, "sampcef_disconnect")
            && Bind(api.process, "sampcef_process")
            && Bind(api.setGameState, "sampcef_set_game_state")
            && Bind(api.setListener, "sampcef_set_listener")
            && Bind(api.inputBlocked, "sampcef_input_blocked")
            && Bind(api.attachedObjects, "sampcef_attached_objects")
            && Bind(api.objectBrowsers, "sampcef_object_browsers")
            && Bind(api.browserTexture, "sampcef_browser_texture")
            && Bind(api.attachTexture, "sampcef_browser_attach_texture")
            && Bind(api.browserFrame, "sampcef_browser_frame")
            && Bind(api.onGlReset, "sampcef_on_gl_reset");
    }

    bool GetEntityPosition(const ENTITY_TYPE *entity, float *xyz) {
        if (!entity || !xyz) {
            return false;
        }

        if (entity->mat) {
            xyz[0] = entity->mat->pos.X;
            xyz[1] = entity->mat->pos.Y;
            xyz[2] = entity->mat->pos.Z;
        } else {
            xyz[0] = entity->vPos.X;
            xyz[1] = entity->vPos.Y;
            xyz[2] = entity->vPos.Z;
        }

        return true;
    }

    CObject *FindObject(int32_t objectId) {
        if (!pNetGame || objectId < 0 || objectId >= MAX_OBJECTS) {
            return nullptr;
        }

        CObjectPool *pool = pNetGame->GetObjectPool();
        return pool ? pool->GetAt(static_cast<OBJECTID>(objectId)) : nullptr;
    }

    int HostObjectPosition(int32_t objectId, float *xyz) {
        CObject *object = FindObject(objectId);

        if (!object || !object->m_pEntity) {
            return 0;
        }

        return GetEntityPosition(object->m_pEntity, xyz) ? 1 : 0;
    }

    void HostInputBlocked(int blocked) {
        inputBlocked = blocked != 0;
    }

    void HostBrowserDestroyed(uint32_t browserId) {
        auto it = textures.find(browserId);

        if (it != textures.end()) {
            if (it->second.texture) {
                RwTextureDestroy(it->second.texture);
            }

            textures.erase(it);
        }

        textureNames.erase(browserId);
    }

    void HostBrowserCreated(uint32_t, int32_t) {
    }

    const std::string &TextureName(uint32_t browserId) {
        auto it = textureNames.find(browserId);

        if (it != textureNames.end()) {
            return it->second;
        }

        char name[64] = {};
        int32_t scale = 1;
        int length = api.browserTexture(browserId, name, sizeof(name), &scale);
        return textureNames.emplace(browserId, length > 0 ? std::string(name) : std::string()).first->second;
    }

    void UploadPixels(BrowserTexture &entry) {
        RwRaster *raster = entry.texture ? entry.texture->raster : nullptr;

        if (!raster) {
            return;
        }

        RwUInt8 *pixels = RwRasterLock(raster, 0, rwRASTERLOCKWRITE | rwRASTERLOCKNOFETCH);

        if (!pixels) {
            return;
        }

        const size_t row = static_cast<size_t>(entry.width) * 4;

        for (int y = 0; y < entry.height; ++y) {
            std::memcpy(pixels + static_cast<size_t>(y) * raster->stride, entry.staging.data() + y * row, row);
        }

        RwRasterUnlock(raster);
    }

    BrowserTexture *EnsureTexture(uint32_t browserId, RwTexture *original) {
        auto it = textures.find(browserId);

        if (it != textures.end() && it->second.texture) {
            return &it->second;
        }

        if (!original || !original->raster || !RwTextureCreate) {
            return nullptr;
        }

        int width = 0;
        int height = 0;

        if (!api.attachTexture(browserId, original->raster->width, original->raster->height, &width, &height)) {
            return nullptr;
        }

        RwRaster *raster = RwRasterCreate(width, height, 32, static_cast<RwInt32>(rwRASTERTYPETEXTURE) | static_cast<RwInt32>(rwRASTERFORMAT8888));

        if (!raster) {
            return nullptr;
        }

        RwTexture *texture = RwTextureCreate(raster);

        if (!texture) {
            RwRasterDestroy(raster);
            return nullptr;
        }

        texture->filterAddressing = (original->filterAddressing & 0xFF00u) | rwFILTERLINEAR;
        std::strncpy(texture->name, "sampcef", sizeof(texture->name) - 1);

        BrowserTexture &entry = textures[browserId];
        entry.texture = texture;
        entry.width = width;
        entry.height = height;
        entry.staging.assign(static_cast<size_t>(width) * height * 4, 0);

        UploadPixels(entry);
        return &entry;
    }

    void UploadFrames() {
        for (auto &pair : textures) {
            BrowserTexture &entry = pair.second;

            if (!entry.texture || entry.staging.empty()) {
                continue;
            }

            if (api.browserFrame(pair.first, entry.staging.data(), entry.width * 4, entry.width, entry.height, 0)) {
                UploadPixels(entry);
            }
        }
    }

    void ReplaceInAtomic(RpAtomic *atomic, RenderState *state) {
        if (!atomic || !atomic->geometry) {
            return;
        }

        RpMaterialList &list = atomic->geometry->matList;

        for (uint32_t browserId : state->browsers) {
            const std::string &name = TextureName(browserId);

            if (name.empty()) {
                continue;
            }

            for (int index = 0; index < list.numMaterials; ++index) {
                RpMaterial *material = list.materials[index];

                if (!material || !material->texture || !std::strstr(material->texture->name, name.c_str())) {
                    continue;
                }

                BrowserTexture *replacement = EnsureTexture(browserId, material->texture);

                if (!replacement) {
                    continue;
                }

                state->swaps->push_back({material, material->texture, material->surfaceProps});

                material->surfaceProps.ambient = kObjectAmbient;
                material->surfaceProps.diffuse = 0.0f;
                material->surfaceProps.specular = 0.0f;
                material->texture = replacement->texture;
                break;
            }
        }
    }

    RpAtomic *AtomicCallback(RpAtomic *atomic, void *data) {
        ReplaceInAtomic(atomic, static_cast<RenderState *>(data));
        return atomic;
    }

    RwObject *FrameObjectCallback(RwObject *object, void *data) {
        if (object && object->type == rpATOMIC) {
            ReplaceInAtomic(reinterpret_cast<RpAtomic *>(object), static_cast<RenderState *>(data));
        }

        return object;
    }

    void RefreshAttachedEntities() {
        attachedEntities.clear();

        int count = api.attachedObjects(nullptr, 0);

        if (count <= 0) {
            return;
        }

        attachedObjects.resize(static_cast<size_t>(count));
        count = api.attachedObjects(attachedObjects.data(), count);

        for (int index = 0; index < count && index < static_cast<int>(attachedObjects.size()); ++index) {
            CObject *object = FindObject(attachedObjects[index]);

            if (object && object->m_pEntity) {
                attachedEntities[object->m_pEntity] = attachedObjects[index];
            }
        }
    }

    void TrackServer() {
        if (!pNetGame) {
            if (trackedNetGame) {
                api.connect(nullptr, 0);
                trackedNetGame = nullptr;
                lastGameState = -1;
            }

            return;
        }

        if (trackedNetGame != pNetGame) {
            trackedNetGame = pNetGame;
            lastGameState = -1;
        }

        int state = pNetGame->GetGameState();

        if (lastGameState == GAMESTATE_CONNECTED && state != GAMESTATE_CONNECTED) {
            api.disconnect();
        }

        lastGameState = state;
        api.connect(pNetGame->m_szHostOrIp, static_cast<uint16_t>(pNetGame->m_iPort));
    }

    void UpdateGameState() {
        bool menuActive = pGame && pGame->IsGamePaused();
        float sfxVolume = 1.0f;

        if (g_libGTASA) {
            uintptr_t menu = g_libGTASA + kFrontEndMenuManagerOffset;
            sfxVolume = static_cast<float>(*reinterpret_cast<int8_t *>(menu + kMenuSfxVolumeOffset)) / kMenuSfxVolumeMax;
        }

        bool inputActive = g_bDialogVisible
            || (pUI && ((pUI->keyboard() && pUI->keyboard()->visible()) || (pUI->dialog() && pUI->dialog()->visible())));

        api.setGameState(menuActive ? 1 : 0, sfxVolume, inputActive ? 1 : 0);
    }

    void UpdateListener() {
        if (!pGame) {
            return;
        }

        CPlayerPed *player = pGame->FindPlayerPed();
        CCamera *camera = pGame->GetCamera();

        if (!player || !player->m_pPed || !camera || !camera->m_matPos) {
            return;
        }

        float listenerPosition[3] = {0.0f, 0.0f, 0.0f};

        if (!GetEntityPosition(&player->m_pPed->entity, listenerPosition)) {
            return;
        }

        const MATRIX4X4 *mat = camera->m_matPos;
        const float listenerFront[3] = {mat->up.X, mat->up.Y, mat->up.Z};
        const float listenerUp[3] = {mat->at.X, mat->at.Y, mat->at.Z};

        api.setListener(listenerPosition, listenerFront, listenerUp, nullptr);
    }
}

namespace SampCefIntegration {
    bool Initialize() {
        if (ready) {
            return true;
        }

        library = dlopen("libsampcef.so", RTLD_NOW);

        if (!library) {
            FLog("sampcef: %s", dlerror());
            return false;
        }

        if (!BindAll()) {
            FLog("sampcef: incompatible libsampcef.so");
            dlclose(library);
            library = nullptr;
            return false;
        }

        static sampcef_host_t host = {
            sizeof(sampcef_host_t),
            HostObjectPosition,
            HostInputBlocked,
            HostBrowserDestroyed,
            HostBrowserCreated,
        };

        const char *gameDir = CGame::GetDataDirectory();

        if (!api.initialize(gameDir, &host)) {
            FLog("sampcef: initialization failed");
            return false;
        }

        ready = true;
        FLog("sampcef: initialized (gameDir=%s)", gameDir ? gameDir : "(null)");
        return true;
    }

    void Process() {
        if (!ready) {
            return;
        }

        TrackServer();
        UpdateGameState();
        UpdateListener();

        api.process();

        RefreshAttachedEntities();
        UploadFrames();
    }

    bool IsInputBlocked() {
        return ready && inputBlocked;
    }

    void PreObjectRender(uintptr_t entityPtr) {
        if (!ready || !entityPtr || attachedEntities.empty()) {
            return;
        }

        auto *entity = reinterpret_cast<ENTITY_TYPE *>(entityPtr);
        auto it = attachedEntities.find(entity);
        RwObject *rwObject = reinterpret_cast<RwObject *>(entity->pRwObject);

        if (it == attachedEntities.end() || !rwObject) {
            return;
        }

        uint32_t browsers[kMaxBrowsersPerObject];
        int count = api.objectBrowsers(it->second, browsers, kMaxBrowsersPerObject);

        if (count <= 0) {
            return;
        }

        ActiveObjectSwaps active;
        active.entity = entityPtr;

        RenderState state{
            std::vector<uint32_t>(browsers, browsers + std::min(count, kMaxBrowsersPerObject)),
            &active.swaps
        };

        if (rwObject->type == rpCLUMP) {
            if (RpClumpForAllAtomics) {
                RpClumpForAllAtomics(reinterpret_cast<RpClump *>(rwObject), AtomicCallback, &state);
            }
        } else if (rwObject->parent) {
            if (RwFrameForAllObjects) {
                RwFrameForAllObjects(reinterpret_cast<RwFrame *>(rwObject->parent), FrameObjectCallback, &state);
            }
        } else {
            AtomicCallback(reinterpret_cast<RpAtomic *>(rwObject), &state);
        }

        if (!active.swaps.empty()) {
            activeObjectSwaps.push_back(std::move(active));
        }
    }

    void PostObjectRender(uintptr_t entityPtr) {
        if (activeObjectSwaps.empty()) {
            return;
        }

        for (auto it = activeObjectSwaps.end(); it != activeObjectSwaps.begin(); ) {
            --it;
            if (it->entity == entityPtr) {
                for (auto swap = it->swaps.rbegin(); swap != it->swaps.rend(); ++swap) {
                    swap->material->texture = swap->texture;
                    swap->material->surfaceProps = swap->surfaceProps;
                }
                activeObjectSwaps.erase(it);
                return;
            }
        }
    }

    void OnGlReset() {
        if (!ready) {
            return;
        }

        for (auto &pair : textures) {
            if (pair.second.texture) {
                UploadPixels(pair.second);
            }
        }

        api.onGlReset();
    }

    void Shutdown() {
        if (!ready) {
            return;
        }

        api.shutdown();

        for (auto &pair : textures) {
            if (pair.second.texture) {
                RwTextureDestroy(pair.second.texture);
            }
        }

        textures.clear();
        textureNames.clear();
        attachedEntities.clear();
        activeObjectSwaps.clear();
        ready = false;
    }
}

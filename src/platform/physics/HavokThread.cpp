#include "PCH.h"

#include "platform/physics/HavokThread.h"

#include <platform/hooks/registry/Registry.h>

#include <Common/Base/hkBase.h>
#include <Common/Base/Memory/Router/hkMemoryRouter.h>

#include <cstddef>
#include <cstdint>

namespace CB::platform::physics {

    namespace {
        namespace engine = CB::platform::hooks::engine;

        /// @brief One thread's bhkThreadMemorySource: Bethesda's holder of a thread's router and of the thread's cache of the Havok heap,
        ///        made as the game makes one for each of its tasklet threads (0x140e8afb0: 600 bytes, the name, 0x5000, its setup put
        ///        off till the thread itself asks, flags 3) and for the threads it registers (0x140ecf200).
        /// @note  Its setup (0x140edb2c0) waits till Havok is up and does nothing on a thread that has a router; else, under the game's
        ///        Havok-setup lock, it makes the source's own cache the router's heap (+0x1c0 the router, its +0x70 the cache at +0x08),
        ///        calls hkMemorySystem::threadInit(router, name, 3) (bhkMemorySystem, 0x140edb9e0: heap and debug the cache, the stack a
        ///        lifo allocator, temp and solver the system's) and hkBaseSystem::initThread (0x140a99650: the router into its TLS slot,
        ///        then the profiler's thread buffer). Its destructor (0x140edb130), on the same thread, undoes them in turn: quitThread
        ///        (0x140a99670), threadQuit (0x140edba80: the lifo's slabs given back), the name let go, the cache's blocks given back to
        ///        the heap. The three are the same in 1.7.104 under the same ids.
        class Source {
            using Ctor = void* (*)(void*, const RE::BSFixedString*, std::uint32_t, bool, std::uint32_t);
            using Step = void (*)(void*);

        public:
            explicit Source(const char* name)
            {
                const RE::BSFixedString fixed(name);
                reinterpret_cast<Ctor>(engine::Resolve(engine::bhkThreadMemorySource_Ctor))(m_bytes, &fixed, 0x5000, true, 3);
                reinterpret_cast<Step>(engine::Resolve(engine::bhkThreadMemorySource_Init))(m_bytes);
            }
            ~Source() { reinterpret_cast<Step>(engine::Resolve(engine::bhkThreadMemorySource_Dtor))(m_bytes); }
            Source(const Source&)            = delete;
            Source& operator=(const Source&) = delete;

        private:
            alignas(16) std::byte m_bytes[600]{};
        };
    }  // namespace

    bool HavokThread(const char* name)
    {
        if (::hkMemoryRouter::getInstancePtr()) return true;
        if (!engine::Available(engine::bhkThreadMemorySource_Ctor) || !engine::Available(engine::bhkThreadMemorySource_Init) ||
            !engine::Available(engine::bhkThreadMemorySource_Dtor))
            return false;
        /// @note The thread's own, its destructor run on it as it ends. A thread of CB's that never ends keeps it.
        thread_local Source source(name);
        return ::hkMemoryRouter::getInstancePtr() != nullptr;
    }

}  // namespace CB::platform::physics

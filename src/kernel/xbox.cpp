#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <winternl.h>
#endif
#include "platform/host.h"
#include "xbox.h"
#include "core/frame_clock.h"
#include "diagnostics/diagnostics.h"
#include "thread_abi.h"
#include "core/disc.h"
#include "core/disc_cache.h"
#include "core/crypto.h"
#include "native_apis.h"
#include "native_guest_roots.h"
#include "input/input.h"
#include "audio/audio.h"
#include "video/gpu.h"
#include "video/interface_marks.h"
#include "audio/rolling.h"
#include "core/subtitles.h"
#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <immintrin.h>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <thread>

namespace smbd {
void reset_frame_history();
void frame_restore_motion(Memory&);
namespace {
constexpr std::uint32_t success=0,invalid_handle=0xC0000008,invalid_parameter=0xC000000D,
    no_memory=0xC0000017,conflicting_addresses=0xC0000018,timeout=0x102,
    name_not_found=0xC0000034,access_denied=0xC0000022,write_protected=0xC00000A2,
    buffer_too_small=0xC0000023,no_media=0xC0000013,end_of_file=0xC0000011;
constexpr std::uint32_t page=4096,kernel_base=0x80010000,return_sentinel=0xFFFFFFF0;
constexpr unsigned max_directory_entries=4096;
constexpr std::uint32_t memory_nozero=0x800000; // Xbox MEM_NOZERO, used by its heap allocator.
void configure_widescreen(Memory& memory,unsigned mode) {
    if(mode>=std::size(display_aspects)) throw std::runtime_error("Invalid game aspect ratio");
    // Standard mode switches off the Xbox widescreen flag. Restore the
    // original widescreen records too, in case the player switches back.
    const auto& display=display_aspects[mode?mode:1];
    memory.store<std::uint32_t>(0x402428,std::bit_cast<std::uint32_t>(display.ratio));
    memory.store<std::uint32_t>(0x40242C,std::bit_cast<std::uint32_t>(display.canvas_width));
    // Original 16:9 layout records: width, height, canvas width/height,
    // safe left/top/right/bottom and centre. Layout 1 is the shorter view.
    for(unsigned layout=0;layout<3;++layout) {
        const auto base=0x4B62C0U+40*layout;
        const float width=layout==1?display.short_width:display.canvas_width;
        for(const auto [offset,value]:{std::pair{0U,width},{8U,display.canvas_width},
            {24U,width-16},{32U,width/2}}) memory.store<std::uint32_t>(base+offset,std::bit_cast<std::uint32_t>(value));
    }
}
std::uint32_t file_access(std::uint32_t access) {
    if(access&GENERIC_READ) access|=FILE_GENERIC_READ;
    if(access&GENERIC_WRITE) access|=FILE_GENERIC_WRITE;
    if(access&GENERIC_EXECUTE) access|=FILE_GENERIC_EXECUTE;
    if(access&GENERIC_ALL) access|=FILE_ALL_ACCESS;
    return access&~(GENERIC_READ|GENERIC_WRITE|GENERIC_EXECUTE|GENERIC_ALL);
}
constexpr std::uint32_t file_share_read_rights=FILE_READ_DATA|FILE_EXECUTE;
std::uint8_t file_access_flags(std::uint32_t access,std::uint32_t share) {
    const auto flags=((access&file_share_read_rights)?2U:0U)|
        ((access&(FILE_WRITE_DATA|FILE_APPEND_DATA))?4U:0U)|((access&DELETE)?8U:0U);
    return static_cast<std::uint8_t>(flags?flags|((share&7)<<4):0U);
}
std::uint32_t align_up(std::uint32_t value,std::uint32_t alignment) {
    if(!alignment || (alignment&(alignment-1)) || value>UINT32_MAX-(alignment-1))
        throw std::runtime_error("Invalid guest allocation alignment or size");
    return (value+alignment-1)&~(alignment-1);
}
struct ThreadExit { std::uint32_t status; };
struct VirtualRelease {
    std::size_t size=0;
    void operator()(std::byte* address) const {if(address) release_virtual_pages(address,size);}
};
char path_character(char ch) {return ch=='/'?'\\':ch>='a' && ch<='z'?char(ch-'a'+'A'):ch;}
std::string folded(std::string_view text) {
    std::string result(text);
    for(auto& ch:result) ch=path_character(ch);
    return result;
}
bool wildcard(std::string_view pattern,std::string_view name) {
    // XAPI 3089F2..308A09 turns *.* into a zero-length STRING, then
    // passes its address (not a null pointer) to NtQueryDirectoryFile.
    if(pattern.empty() || pattern=="*.*" || pattern=="*") return true;
    const auto a=folded(pattern),b=folded(name);
    std::size_t i=0,j=0,star=std::string::npos,matched=0;
    while(j<b.size()) {
        if(i<a.size() && (a[i]=='?' || a[i]==b[j])) {++i;++j;}
        else if(i<a.size() && a[i]=='*') {star=i++;matched=j;}
        else if(star!=std::string::npos) {i=star+1;j=++matched;}
        else return false;
    }
    while(i<a.size() && a[i]=='*') ++i;
    return i==a.size();
}
std::uint32_t file_error(DWORD error) {
    switch(error) {
    case ERROR_FILE_NOT_FOUND:return name_not_found;case ERROR_PATH_NOT_FOUND:return 0xC000003A;
    case ERROR_ACCESS_DENIED:return access_denied;case ERROR_SHARING_VIOLATION:return 0xC0000043;
    case ERROR_ALREADY_EXISTS:case ERROR_FILE_EXISTS:return 0xC0000035;
    case ERROR_DISK_FULL:case ERROR_HANDLE_DISK_FULL:return 0xC000007F;
    case ERROR_INVALID_PARAMETER:case ERROR_INVALID_NAME:return invalid_parameter;
    case ERROR_DIR_NOT_EMPTY:return 0xC0000101;case ERROR_HANDLE_EOF:return end_of_file;
    case ERROR_WRITE_PROTECT:return write_protected;case ERROR_NOT_ENOUGH_MEMORY:return no_memory;
    case ERROR_NOT_SUPPORTED:return 0xC00000BB;
    case ERROR_OPERATION_ABORTED:return 0xC0000120;
    default:throw std::runtime_error(std::format("Unmapped native file error {}",error));
    }
}
#ifdef _WIN32
bool file_write_through(HANDLE file) {
    using Query=NTSTATUS(NTAPI*)(HANDLE,PIO_STATUS_BLOCK,PVOID,ULONG,FILE_INFORMATION_CLASS);
    const auto query=reinterpret_cast<Query>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"NtQueryInformationFile"));
    IO_STATUS_BLOCK status{};ULONG mode=0;
    if(!query || query(file,&status,&mode,sizeof(mode),static_cast<FILE_INFORMATION_CLASS>(16))<0)
        throw std::runtime_error("Cannot query native file mode");
    return (mode&2)!=0;
}
std::uint32_t dos_error(std::uint32_t status) {
    using Convert=ULONG(WINAPI*)(LONG);
    static const auto convert=reinterpret_cast<Convert>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"RtlNtStatusToDosError"));
    if(!convert) throw std::runtime_error("Native NTSTATUS conversion is unavailable");
    return convert(static_cast<LONG>(status));
}
#endif
}
struct Xbox::State {
    enum class ThreadState { ready,running,waiting,ended };
    enum class WaitKind { none,critical,objects,delay };
    struct IoApc {std::uint32_t routine,context,status;};
    struct Thread {
        State* host=nullptr;
        Cpu cpu;
        void* fiber=nullptr;
        std::uint32_t object=0,tib=0,stack=0,stack_size=0,tls_size=0;
        std::uint32_t routine=0,context=0,system=0,id=0,exit_status=0;
        ThreadState state=ThreadState::ready;
        bool suspended=false,entry=false,boosted=false;
        unsigned suspend_count=0;
        std::uint32_t wait_object=0;
        WaitKind wait_kind=WaitKind::none;
        bool alertable=false;
        std::deque<IoApc> apcs;
        std::chrono::steady_clock::time_point due=std::chrono::steady_clock::time_point::max();
    };
    struct AlertableWait {
        Thread& thread;bool prior;
        AlertableWait(Thread& value,bool enabled):thread(value),prior(value.alertable){thread.alertable=enabled;}
        ~AlertableWait(){thread.alertable=prior;}
    };
    struct ObjectWait {
        Thread& thread;
        std::span<const std::uint32_t> objects;
        bool all;
        std::optional<std::uint32_t> result;
    };
    enum class AllocationKind { pool,virtual_memory,stack,cache };
    struct Allocation {
        std::uint32_t size,protect;
        std::vector<std::uint32_t> pages;
        AllocationKind kind=AllocationKind::pool;
        std::unique_ptr<std::byte,VirtualRelease> storage;
    };
    struct OpenFile {
        DiscEntry entry{};
        std::string path,share_path,link,pattern;
        std::uint64_t position=0;
        std::uint32_t access=0,share=0,options=0;
        bool device=false,listing_loaded=false,delete_on_close=false;
        HANDLE native=INVALID_HANDLE_VALUE;
        std::filesystem::path host_path;
        ~OpenFile() {if(native!=INVALID_HANDLE_VALUE) CloseHandle(native);}
        std::vector<DiscEntry> listing;
        std::size_t listing_position=0;
    };
    struct Object {
        enum class Kind { thread,event,semaphore,file,link };
        Kind kind; std::uint32_t address; Thread* thread=nullptr;
        std::shared_ptr<OpenFile> file;
    };
    struct PendingIo {
        OVERLAPPED overlap{};
        std::shared_ptr<OpenFile> file;
        HANDLE native=INVALID_HANDLE_VALUE;
        std::uint32_t file_object=0,event=0,status=0,ordinal=0,callsite=0,requested=0,buffer=0;
        Thread* issuer=nullptr;
        std::uint32_t apc_routine=0,apc_context=0;
        std::uint64_t offset=0;
        bool active=false;
#ifdef _WIN32
        ~PendingIo() {if(overlap.hEvent) CloseHandle(overlap.hEvent);}
#endif
    };
    Xbe& image;
    Memory& memory;
    std::span<std::byte> ram;
    std::unique_ptr<Disc> disc;
    std::shared_ptr<OpenFile> disc_io;
    std::array<PendingIo,32> pending_io{};
    unsigned pending_io_count=0;
    XboxHost host;
    Input* input=nullptr;
    std::unique_ptr<Input> owned_input;
    struct InputHandle {
        std::uint32_t id=0,port=0;
        GamepadState last{};
        bool removed=false;
        std::uint32_t feedback=0,event=0;
    };
    unsigned pending_feedback=0;
    std::array<InputHandle,32> input_handles{};
    std::uint32_t next_input_handle=0xF2000000;
    // Declared before the mixer so its bound sample memory outlives the voices.
    std::unique_ptr<ClassicRolling> classic_rolling;
    struct RollingPlayer {bool classic=false;unsigned idle=0;};
    std::array<RollingPlayer,ClassicRolling::players> rolling_players{};
    std::unique_ptr<Audio> audio;
    std::uint32_t audio_device=0,audio_references=0;
    float output_gain=1;
    struct AudioBuffer {
        std::uint32_t raw,descriptor,voice,identifier,references=1,data=0,size=0,owned_data=0;
        AudioFormat format;
    };
    std::map<std::uint32_t,AudioBuffer> audio_buffers;
    Renderer* graphics=nullptr;
    std::unique_ptr<Renderer> owned_graphics;
    std::unique_ptr<Gpu> gpu;
    std::uint32_t gpu_cursor=0;
    bool graphics_initialized=false;
    bool live=false;
    bool ethernet_initialized=false;
    std::uint32_t ethernet_state=0;
    DiscCache read_cache;
    std::uint32_t cache_allocation=0,cache_pages=0;
    std::set<std::uint32_t> persistent_pages;
    std::filesystem::path user_root;
    std::map<std::string,std::string> links{{"\\??\\D:","\\Device\\CdRom0"}};
    std::array<std::byte,65536> kernel_image{};
    KernelServices services;
    GuestClock clock;
    ExecutionDiagnostic diagnostic;
    std::array<std::uint64_t,512> service_calls{};
    std::uint64_t apcs_delivered=0;
    std::deque<BootIo> io_trace;
    std::map<std::uint32_t,Allocation> allocations;
    std::array<std::uint32_t,5> last_failed_allocation{};
    struct MemoryStatus {
        std::uint32_t allocations=0,reserved=0,committed=0,unallocated=0,largest_free=0,cache=0;
        std::uint32_t available_physical=0;
    };
    struct MemoryOperation {
        std::uint64_t tick=0;
        std::uint32_t ordinal=0,thread=0,callsite=0,result=0,base_before=0,size_before=0,base_after=0,size_after=0;
        std::array<std::uint32_t,5> arguments{};
        unsigned argument_count=0;
        bool failed=false;
        MemoryStatus failure_memory;
    };
    struct TextureLock {
        std::uint64_t tick=0;
        std::uint32_t callsite=0,resource=0,level=0,output=0,rectangle=0,flags=0,pitch=0,pointer=0;
        std::array<std::uint32_t,5> header{};
        bool texture=false,header_readable=false,completed=false;
    };
    struct ModeChange {
        std::uint64_t tick=0;
        std::array<std::uint32_t,4> state{}; // mode 6C9354, scene 6C9288, menu 8B2680, party 8B23D1.
    };
    // Fixed rings retain context for a failure report; no per-event file IO or allocation.
    std::array<MemoryOperation,64> memory_history{};
    std::array<MemoryOperation,16> memory_failures{};
    std::array<TextureLock,16> texture_history{};
    std::array<ModeChange,64> mode_history{};
    std::uint64_t memory_operations=0,memory_failure_count=0,texture_locks=0,mode_changes=0;
    std::map<std::uint32_t,Object> handles;
    struct Timer { std::chrono::steady_clock::time_point due; std::uint32_t period,dpc; };
    std::map<std::uint32_t,Timer> timers;
    std::deque<std::uint32_t> dpcs;
    std::map<std::uint32_t,unsigned> object_references;
    std::map<std::uint32_t,Object> objects;
    std::map<std::uint32_t,std::uint32_t> object_pages;
    std::vector<std::unique_ptr<Thread>> threads;
    std::vector<ObjectWait*> object_waiters; // In registration order, including suspended waiters.
    Thread* current=nullptr;
    Thread* frame_thread=nullptr;
    void* scheduler=nullptr;
    bool converted=false,stopping=false,entry_returned=false,dispatcher_entered=false;
    std::string boundary,last_debug_print;
    std::uint32_t next_handle=0x100,next_thread=4,heap_begin=0,gdt=0,kernel_cursor=0x1000,tick_address=0,shutdown_head=0;
    std::uint32_t thread_type=0,event_type=0,semaphore_type=0,file_type=0;
    std::uint32_t flicker_filter=0;
    bool luma_filter=false;
    std::vector<std::uint32_t> shutdown_registrations;
    std::size_t next_runnable=0;
    bool reap_threads=false;
    std::uint64_t performance_frequency=1000000000;
    std::chrono::steady_clock::time_point started=std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point quantum_due;
    std::chrono::steady_clock::time_point video_started;
    std::uint64_t video_ticks=0,vblank_callbacks=0;
    FrameClock source_clock;
    bool movie_pacing=false;
    FrameClock::Time frame_started{};
    double frame_debt=0,logic_fraction=0,stage_time=0;
    std::uint32_t stage_expected=UINT32_MAX;
    std::uint32_t stage_groups=0;
    std::uint32_t stage_group_count=0;
    bool in_frame_loop=false,frame_display_paced=false;
    struct Presentation {
        const FramePresentation* layout=nullptr;
        std::uint32_t flags=0;
        std::array<std::uint32_t,8> registers{};
        std::array<std::byte,0x308> frame{};
    };
    std::array<Presentation,16> presentations{};
    unsigned presentation_count=0,presentation_replay=0;
    struct GoalCrossing { bool pending=false;std::uint32_t goal=0,group=0;std::uint8_t type=0; };
    std::array<std::array<GoalCrossing,2>,8> goal_crossings{};
    bool sampling_goals=false;
    FrameClock::Time timing_started{},timing_finished{};
    std::uint64_t simulation_steps=0,timing_epochs=0;
    std::uint32_t timing_mode=UINT32_MAX,timing_scene=UINT32_MAX,frame_loop=0;

    State(Xbe& image,Memory& memory,std::span<std::byte> ram,const std::filesystem::path& disc_path,XboxHost host):image(image),memory(memory),ram(ram),host(std::move(host)) {
        if(ram.size()!=64*1024*1024 || !image.supported()) throw std::runtime_error("Native Xbox requires the verified image and 64 MiB RAM");
        frame_step={};reset_frame_history();
        if(!disc_path.empty()) {
            disc=std::make_unique<Disc>(disc_path);
            disc->verified_executable();
            disc_io=std::make_shared<OpenFile>();
            disc_io->native=CreateFileW(disc_path.c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
                FILE_FLAG_OVERLAPPED|FILE_FLAG_RANDOM_ACCESS,nullptr);
            if(disc_io->native==INVALID_HANDLE_VALUE) throw std::runtime_error("Cannot open mounted disc for native asynchronous reads");
        }
        user_root=std::filesystem::absolute(this->host.storage.empty()?std::filesystem::path("data/user"):this->host.storage).lexically_normal();
        if(std::filesystem::weakly_canonical(user_root)!=user_root)
            throw std::runtime_error("Native storage path crosses a reparse point");
        std::filesystem::create_directories(user_root/"TDATA");
        std::filesystem::create_directories(user_root/"UDATA");
        heap_begin=align_up(image.base+image.image_size,page);
        memory.map(kernel_base,kernel_image);
        memory.map(0x80000000U+heap_begin,ram.subspan(heap_begin));
        memory.map(0xF0000000U+heap_begin,ram.subspan(heap_begin));
        {
            // Shared original camera aspect and horizontal canvas width. Their
            // only indexed readers configure cameras/culling and the UI canvas.
            if(memory.load<std::uint32_t>(0x402428)!=0x3FE38E39U || memory.load<std::uint32_t>(0x40242C)!=0x44555555U)
                throw std::runtime_error("Original widescreen constants do not match the supported game");
            for(unsigned layout=0;layout<3;++layout) {
                const auto base=0x4B62C0U+40*layout;
                const float width=layout==1?640.0f:480.0f*16/9;
                for(const auto [offset,value]:{std::pair{0U,width},{8U,480.0f*16/9},{24U,width-16},{32U,width/2}})
                    if(memory.load<std::uint32_t>(base+offset)!=std::bit_cast<std::uint32_t>(value))
                        throw std::runtime_error("Original UI canvas does not match the supported game");
            }
            configure_widescreen(memory,this->host.aspect);
        }
#ifdef _WIN32
        LARGE_INTEGER frequency{};
        QueryPerformanceFrequency(&frequency);performance_frequency=frequency.QuadPart;
#endif
        clock={this,[](void* context) {
            const auto& host=*static_cast<State*>(context);
            const auto ns=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now()-host.started).count());
            return (ns/1000000000)*733333333+(ns%1000000000)*733333333/1000000000;
        }};
        services.context=this;
        services.publish_memory=[](void* context) {
            auto& state=*static_cast<State*>(context);
            state.memory.publish_writes();
            if(state.host.publish_memory) state.host.publish_memory();
        };
        services.debug_print=[](void* context,std::string_view text) {
            // The game also prints recoverable warnings. Log each new message once
            // and keep the latest for an assertion that stops at the next INT3.
            auto& state=*static_cast<State*>(context);
            while(!text.empty() && (text.back()=='\n' || text.back()=='\r' || !text.back())) text.remove_suffix(1);
            if(state.last_debug_print==text) return;
            state.last_debug_print=text;
            diagnostic_record("{\"type\":\"guest_debug_print\",\"message\":"+json(text)+'}');
        };
        bind<252>(); bind<253>(); bind<255>(); bind<258>(); bind<187>(); bind<184>(); bind<199>(); bind<217>();
        bind<165>(); bind<166>(); bind<171>(); bind<173>(); bind<179>(); bind<180>(); bind<182>();
        bind<15>(); bind<17>(); bind<23>(); bind<291>(); bind<277>(); bind<294>(); bind<306>();
        bind<301>(); bind<103>(); bind<104>(); bind<129>(); bind<160>(); bind<161>();
        bind<126>(); bind<127>(); bind<128>(); bind<143>(); bind<99>(); bind<238>(); bind<49>(); bind<47>();
        bind<107>(); bind<108>(); bind<112>(); bind<113>(); bind<119>(); bind<137>(); bind<149>(); bind<150>(); bind<97>();
        bind<145>(); bind<159>(); bind<158>(); bind<189>(); bind<193>(); bind<225>(); bind<186>(); bind<222>();
        bind<232>();bind<233>(); bind<234>(); bind<246>(); bind<250>(); bind<24>(); bind<289>(); bind<279>(); bind<269>();
        bind<304>(); bind<305>();
        bind<67>(); bind<69>(); bind<190>(); bind<196>(); bind<198>(); bind<202>(); bind<203>();
        bind<207>(); bind<210>(); bind<211>(); bind<215>(); bind<218>(); bind<219>(); bind<226>(); bind<236>();
        bind<327>();bind<328>();
        bind<2>();
        bind<167>();bind<172>();bind<178>();bind<181>();bind<37>();
        bind<124>();bind<144>();bind<224>();bind<231>();bind<151>();
        bind<260>();bind<308>();bind<335>();bind<336>();bind<337>();bind<340>();
        for(const auto& section:image.sections) {
            memory.store<std::uint32_t>(section.header_address+24,section.preloaded()?1:0);
            for(const auto pointer:{section.head_reference,section.tail_reference}) if(pointer) memory.store<std::uint16_t>(pointer,0);
        }
        for(const auto& section:image.sections) if(section.preloaded()) for(const auto pointer:{section.head_reference,section.tail_reference})
            if(pointer) memory.store<std::uint16_t>(pointer,memory.load<std::uint16_t>(pointer)+1);
        gdt=allocate(64,page,true,PAGE_READWRITE)|0x80000000U;
        memory.store<std::uint64_t>(gdt+8,0x00CF9B000000FFFF);
        memory.store<std::uint64_t>(gdt+16,0x00CF93000000FFFF);
        // This describes the native compatibility module. It contains no original
        // kernel INIT section or executable instruction stream to patch.
        // Fixed PE32 layout, independent of host header packing.
        const auto set16=[&](std::size_t at,std::uint16_t value) {std::memcpy(kernel_image.data()+at,&value,2);};
        const auto set32=[&](std::size_t at,std::uint32_t value) {std::memcpy(kernel_image.data()+at,&value,4);};
        set16(0,0x5A4D);set32(0x3C,0x100); // MZ, PE header offset
        set32(0x100,0x4550);set16(0x104,0x14C);set16(0x106,1); // PE, i386, one section
        set16(0x114,0xE0);set16(0x118,0x10B); // PE32 optional header
        set32(0x134,kernel_base);set32(0x138,page);set32(0x13C,512);
        set32(0x150,static_cast<std::uint32_t>(kernel_image.size()));set32(0x154,page);
        constexpr std::size_t section_header=0x1F8;
        std::memcpy(kernel_image.data()+section_header,".data",5);
        set32(section_header+8,static_cast<std::uint32_t>(kernel_image.size()-page));
        set32(section_header+12,page);set32(section_header+36,0xC0000040); // Read/write initialized data
        for(const auto& import : image.imports) memory.store<std::uint32_t>(import.address,0xFFF00000U+import.ordinal*16);
        const auto version=export_data(324,8);
        memory.store<std::uint16_t>(version,1); memory.store<std::uint16_t>(version+4,5838);
        export_data(322,8); // Retail ABI flags; the host has no devkit peripherals.
        tick_address=export_data(156,4);
        memory.store<std::uint32_t>(export_data(40,4),3); // Cache partitions 3, 4, 5.
        // IdexChannelObject is data, never a call target. The native file
        // service has no IDE interrupt routines or outstanding hardware IRPs.
        export_data(357,page);
        export_data(164,4); // Cold native launch: no dashboard launch-data page.
        memory.store<std::uint32_t>(export_data(356,4),6); // Standard AV mode: native-resolution SD profile.
        shutdown_head=export_data(0,8);
        memory.store<std::uint32_t>(shutdown_head,shutdown_head); memory.store<std::uint32_t>(shutdown_head+4,shutdown_head);
        thread_type=export_data(259,28); event_type=export_data(16,28); semaphore_type=export_data(21,28);
        file_type=export_data(71,28);
        const auto name=export_data(326,64);
        constexpr std::string_view executable="\\Device\\CdRom0\\default.xbe";
        memory.store<std::uint16_t>(name,static_cast<std::uint16_t>(executable.size()));
        memory.store<std::uint16_t>(name+2,static_cast<std::uint16_t>(executable.size()+1));
        memory.store<std::uint32_t>(name+4,name+8);
        std::memcpy(memory.access(name+8,executable.size()+1),executable.data(),executable.size()+1);
        initialize_save_identity();
    }
    ~State() {
        if(gpu) set_interface_hooks({});
        for(auto& request:pending_io) if(request.active) {
            CancelIoEx(request.native,&request.overlap);
            DWORD transferred=0;GetOverlappedResult(request.native,&request.overlap,&transferred,TRUE);
        }
        for(const auto& [address,block]:allocations) if(block.storage) memory.unmap_dynamic(address,block.size);
        for(auto& thread : threads) if(thread->fiber) DeleteFiber(thread->fiber);
        if(converted) ConvertFiberToThread();
    }
    template<unsigned Ordinal> static void dispatch_kernel(void* context,Cpu& cpu,Memory&) {
        auto& state=*static_cast<State*>(context);
        if constexpr(Ordinal==15 || Ordinal==17 || Ordinal==37 || Ordinal==165 || Ordinal==166 ||
                     Ordinal==167 || Ordinal==171 || Ordinal==172 || Ordinal==184 || Ordinal==199) {
            MemoryOperation event;event.tick=state.simulation_steps;event.ordinal=Ordinal;
            event.thread=state.current?state.current->id:0;event.callsite=state.diagnostic_word(cpu.registers[esp]);
            event.argument_count=Ordinal==166 || Ordinal==184?5:Ordinal==199?3:Ordinal==15 || Ordinal==167 || Ordinal==172?2:1;
            for(unsigned i=0;i<event.argument_count;++i) event.arguments[i]=state.diagnostic_word(cpu.registers[esp]+4+i*4);
            if constexpr(Ordinal==184 || Ordinal==199) {
                event.base_before=state.diagnostic_word(event.arguments[0]);
                event.size_before=state.diagnostic_word(event.arguments[Ordinal==184?2:1]);
            }
            state.service<Ordinal>(cpu);event.result=cpu.registers[eax];
            if constexpr(Ordinal==184 || Ordinal==199) {
                event.base_after=state.diagnostic_word(event.arguments[0]);
                event.size_after=state.diagnostic_word(event.arguments[Ordinal==184?2:1]);
            }
            if constexpr(Ordinal==37 || Ordinal==184 || Ordinal==199) event.failed=static_cast<std::int32_t>(event.result)<0;
            else if constexpr(Ordinal==15 || Ordinal==165 || Ordinal==166 || Ordinal==167) event.failed=event.result==0;
            if(event.failed) {
                event.failure_memory=state.memory_status();
                state.memory_failures[state.memory_failure_count++%state.memory_failures.size()]=event;
            }
            state.memory_history[state.memory_operations++%state.memory_history.size()]=event;
        } else state.service<Ordinal>(cpu);
    }
    template<unsigned Ordinal> void bind() {services.entries[Ordinal]=dispatch_kernel<Ordinal>;}
    std::uint32_t export_data(unsigned ordinal,std::uint32_t size) {
        kernel_cursor=align_up(kernel_cursor,16);
        if(size>kernel_image.size()-kernel_cursor) throw std::runtime_error("Native kernel data exceeds its module");
        const auto address=kernel_base+kernel_cursor;
        kernel_cursor+=size;
        for(const auto& import : image.imports) if(import.ordinal==ordinal) memory.store<std::uint32_t>(import.address,address);
        return address;
    }
    void initialize_save_identity() {
        const auto path=user_root/"storage.key";
        const auto attributes=GetFileAttributesW(path.c_str());
        if(attributes!=INVALID_FILE_ATTRIBUTES && (attributes&FILE_ATTRIBUTE_REPARSE_POINT))
            throw std::runtime_error("Native save identity is a reparse point");
        std::array<std::byte,32> identity{};
        if(!std::filesystem::exists(path)) {
#ifdef _WIN32
            if(BCryptGenRandom(nullptr,reinterpret_cast<PUCHAR>(identity.data()),static_cast<ULONG>(identity.size()),BCRYPT_USE_SYSTEM_PREFERRED_RNG)<0)
                throw std::runtime_error("Cannot create native save identity");
#else
            random_bytes(identity.data(),identity.size());
#endif
            write_text(path,std::string_view(reinterpret_cast<const char*>(identity.data()),identity.size()),false);
        }
        File file(path);
        if(file.size()!=identity.size()) throw std::runtime_error("Invalid storage.key; preserve it with your saves");
        file.read(0,identity);
        std::memcpy(memory.access(export_data(323,16),16),identity.data(),16);
        const auto certificate=image.data(u32(image.data(image.base+0x118,4),0),0x1D0);
        const auto derive=[&](std::uint32_t destination,unsigned offset) {
            const auto digest=xbox_hmac(Bytes(identity).subspan(16),Bytes(certificate).subspan(offset,16));
            std::memcpy(memory.access(destination,16),digest.data(),16);
        };
        derive(export_data(325,16),0xC0);derive(export_data(353,16),0xB0);
        const auto alternate=export_data(354,256);
        for(unsigned i=0;i<16;++i) derive(alternate+i*16,0xD0+i*16);
        diagnostic_record("{\"type\":\"storage_ready\",\"root\":"+json(path_text(user_root))+'}');
    }
    std::uint32_t available_memory() const {
        std::uint64_t used=heap_begin;
        for(const auto& [address,block]:allocations)
            used+=std::ranges::count_if(block.pages,[](auto value){return value!=0;})*page;
        return used<ram.size()?static_cast<std::uint32_t>(ram.size()-used):0;
    }
    bool commit_virtual(std::uint32_t address,Allocation& block,std::uint32_t first,std::uint32_t last,std::uint32_t protect) {
        const auto missing=std::ranges::count(block.pages.begin()+first,block.pages.begin()+last,0U);
        if(std::uint64_t(missing)*page>available_memory() ||
            !commit_virtual_pages(block.storage.get()+first*page,(last-first)*page)) return false;
        for(auto index=first;index<last;) {
            if(block.pages[index]) {++index;continue;}
            const auto start=index;while(index<last && !block.pages[index]) ++index;
            memory.map_dynamic(address+start*page,{block.storage.get()+start*page,(index-start)*page});
        }
        std::fill(block.pages.begin()+first,block.pages.begin()+last,protect);return true;
    }
    std::uint32_t reserve_virtual(std::uint32_t size,std::uint32_t requested,std::uint32_t flags,std::uint32_t protect) {
        constexpr std::uint32_t granularity=65536,limit=0x7FFF0000;
        const auto lower=align_up(static_cast<std::uint32_t>(ram.size()),granularity);
        // This direct RAM window is already mapped. Use the remaining Xbox
        // user address space for pageable allocations backed by native services.
        const auto offset=requested&(granularity-1);
        const auto needed=std::uint64_t(size)+offset;
        if(needed>limit-lower) return 0;
        size=align_up(static_cast<std::uint32_t>(needed),page);
        auto cursor=lower;
        if(requested) cursor=requested&~(granularity-1);
        else if(flags&MEM_TOP_DOWN) {
            cursor=(limit-size)&~(granularity-1);
            for(auto it=allocations.rbegin();it!=allocations.rend();++it) {
                const auto& [base,block]=*it;
                if(cursor>=std::uint64_t(base)+block.size) break;
                if(std::uint64_t(cursor)+size<=base) continue;
                if(base<size || base-size<lower) return 0;
                cursor=(base-size)&~(granularity-1);
            }
        }
        if(!(flags&MEM_TOP_DOWN) || requested) for(const auto& [base,block]:allocations) {
            if(std::uint64_t(cursor)+size<=base) break;
            if(cursor>=std::uint64_t(base)+block.size) continue;
            if(requested) return 0;
            cursor=align_up(base+block.size,granularity);
        }
        if(cursor<lower || std::uint64_t(cursor)+size>limit) return 0;
        Allocation block{size,protect,std::vector<std::uint32_t>(size/page),AllocationKind::virtual_memory,{}};
        block.storage.get_deleter().size=size;
        block.storage.reset(reserve_virtual_pages(size));
        if(!block.storage) return 0;
        if((flags&MEM_COMMIT) && !commit_virtual(cursor,block,0,size/page,protect)) return 0;
        allocations.emplace(cursor,std::move(block));return cursor;
    }
    std::uint32_t allocate(std::uint32_t size,std::uint32_t alignment,bool committed,std::uint32_t protect,
                           std::uint32_t requested=0,std::uint32_t lowest=0,std::uint32_t highest=UINT32_MAX,bool clear=true,bool top_down=false) {
        const auto fail=[&] {last_failed_allocation={size,alignment,requested,lowest,highest};return 0U;};
        alignment=std::max(alignment,page);
        if(!size || size>ram.size() || alignment>ram.size() || !std::has_single_bit(alignment) ||
            lowest>=ram.size() || highest<lowest) return fail();
        size=align_up(size,page);
        if(committed && size>available_memory()) return fail();
        const auto lower=align_up(std::max(heap_begin,lowest),alignment);
        const auto upper=std::min<std::uint64_t>(ram.size(),static_cast<std::uint64_t>(highest)+1);
        auto cursor=lower;
        if(top_down && !requested) {
            if(upper<size || upper-size<lower) return fail();
            cursor=static_cast<std::uint32_t>(upper-size)&~(alignment-1);
            for(auto it=allocations.rbegin();it!=allocations.rend();++it) {
                const auto& [base,block]=*it;
                if(cursor>=static_cast<std::uint64_t>(base)+block.size) break;
                if(static_cast<std::uint64_t>(cursor)+size<=base) continue;
                if(base<size || base-size<lower) return fail();
                cursor=(base-size)&~(alignment-1);
            }
            if(cursor<lower) return fail();
        }
        if(requested) { if(requested<heap_begin || (requested&(page-1))) return fail(); cursor=requested; }
        if(!top_down || requested) for(const auto& [base,block] : allocations) {
            if(static_cast<std::uint64_t>(cursor)+size<=base) break;
            if(cursor>=static_cast<std::uint64_t>(base)+block.size) continue;
            if(requested) return fail();
            cursor=align_up(base+block.size,alignment);
        }
        if(static_cast<std::uint64_t>(cursor)+size>ram.size() || static_cast<std::uint64_t>(cursor)+size-1>highest) return fail();
        allocations.emplace(cursor,Allocation{size,protect,std::vector<std::uint32_t>(size/page,committed?protect:0U)});
        if(committed && clear) std::memset(memory.access(cursor,size),0,size);
        return cursor;
    }
    auto allocation(std::uint32_t address) {
        const auto alias=address&0xF0000000U;
        const bool physical=address>=0x80000000U;
        if(physical && alias!=0x80000000U && alias!=0xF0000000U) return allocations.end();
        if(physical) address&=0x0FFFFFFF;
        auto found=allocations.upper_bound(address);
        if(found==allocations.begin()) return allocations.end();
        --found;
        return address-found->first<found->second.size && !(physical && found->second.storage)?found:allocations.end();
    }
    void release_allocation(std::uint32_t base) {
        const auto found=allocations.find(base);
        if(found==allocations.end()) return;
        if(found->second.storage) memory.unmap_dynamic(found->first,found->second.size);
        if(gpu && found->first<0x10000000U) gpu->invalidate_memory(found->first,found->second.size);
        allocations.erase(found);
    }
    std::uint32_t cache_size(std::uint32_t pages) {
        if(pages>ram.size()/page) return invalid_parameter;
        const auto previous=cache_allocation,previous_pages=cache_pages;
        read_cache.storage({});
        if(previous) release_allocation(previous);
        cache_allocation=pages?allocate(pages*page,page,true,PAGE_READWRITE):0;
        if(pages && !cache_allocation) {
            cache_allocation=previous_pages?allocate(previous_pages*page,page,true,PAGE_READWRITE,previous):0;
            if(previous_pages && !cache_allocation) throw std::runtime_error("Could not restore native disc-cache reservation");
            cache_pages=previous_pages;
        } else cache_pages=pages;
        if(cache_allocation) {
            allocations.at(cache_allocation).kind=AllocationKind::cache;
            read_cache.storage(ram.subspan(cache_allocation,cache_pages*page));
        }
        return cache_pages==pages?success:no_memory;
    }
    std::uint32_t argument(const Cpu& cpu,unsigned index) { return memory.load<std::uint32_t>(cpu.registers[esp]+4+index*4); }
    Bytes diagnostic_bytes(std::uint32_t address,std::size_t size) const {
        if(address>=ram.size() && address<0x80000000U) {
            auto found=allocations.upper_bound(address);
            if(found==allocations.begin()) return {};
            --found;const auto offset=address-found->first;
            if(!found->second.storage || offset>=found->second.size) return {};
            size=std::min<std::size_t>(size,found->second.size-offset);
            try {return {static_cast<const std::byte*>(memory.access(address,size)),size};} catch(...) {return {};}
        }
        const auto alias=address&0xF0000000U;
        if(!address || (alias && alias!=0x80000000U && alias!=0xF0000000U)) return {};
        address&=0x0FFFFFFFU;
        if(alias && address<heap_begin) return {}; // Kernel exports are not physical-RAM aliases.
        if(address>=ram.size()) return {};
        return ram.subspan(address,std::min(size,ram.size()-address));
    }
    std::uint32_t diagnostic_word(std::uint32_t address) const {
        const auto bytes=diagnostic_bytes(address,4);return bytes.size()==4?u32(bytes,0):0;
    }
    MemoryStatus memory_status() const {
        MemoryStatus result;result.allocations=static_cast<std::uint32_t>(allocations.size());
        result.available_physical=available_memory();
        std::uint32_t cursor=heap_begin;
        for(const auto& [address,block]:allocations) {
            if(!block.storage) {
                if(address>cursor) {result.unallocated+=address-cursor;result.largest_free=std::max(result.largest_free,address-cursor);}
                cursor=address+block.size;
            }
            result.reserved+=block.size;
            result.committed+=static_cast<std::uint32_t>(std::ranges::count_if(block.pages,[](auto protect){return protect!=0;})*page);
            if(block.kind==AllocationKind::cache) result.cache+=block.size;
        }
        if(cursor<ram.size()) {
            const auto tail=static_cast<std::uint32_t>(ram.size()-cursor);
            result.unallocated+=tail;result.largest_free=std::max(result.largest_free,tail);
        }
        return result;
    }
    void record_mode() {
        const std::array values{diagnostic_word(0x6C9354),diagnostic_word(0x6C9288)&0xFFFFU,
            diagnostic_word(0x8B2680)&0xFFU,diagnostic_word(0x8B23D1)&0xFFU};
        if(!mode_changes || mode_history[(mode_changes-1)%mode_history.size()].state!=values)
            mode_history[mode_changes++%mode_history.size()]={simulation_steps,values};
    }
    std::string failure_report(const Cpu& cpu) {
        record_mode();
        const auto words=[](std::span<const std::uint32_t> values) {
            std::string result="[";
            for(auto value:values) {if(result.size()>1) result+=',';result+=json(hex32(value));}
            return result+']';
        };
        const auto status=[](const MemoryStatus& value) {
            return std::format("{{\"allocations\":{},\"reserved_bytes\":{},\"committed_bytes\":{},\"available_physical_bytes\":{},\"unallocated_address_bytes\":{},\"largest_unallocated_range\":{},\"disc_cache_bytes\":{}}}",
                value.allocations,value.reserved,value.committed,value.available_physical,value.unallocated,value.largest_free,value.cache);
        };
        const auto events=[&](const auto& ring,std::uint64_t count,const auto& serialize) {
            std::string result="[";
            for(std::uint64_t i=count-std::min<std::uint64_t>(count,ring.size());i<count;++i) {
                if(result.size()>1) result+=',';result+=serialize(ring[i%ring.size()]);
            }
            return result+']';
        };
        const auto operation=[&](const MemoryOperation& event) {
            return std::format("{{\"tick\":{},\"ordinal\":{},\"thread\":{},\"callsite\":{},\"arguments\":{},\"return\":{},\"failed\":{},\"base_before\":{},\"size_before\":{},\"base_after\":{},\"size_after\":{},\"memory_at_failure\":{}}}",
                event.tick,event.ordinal,event.thread,json(hex32(event.callsite)),words(std::span(event.arguments).first(event.argument_count)),
                json(hex32(event.result)),event.failed,json(hex32(event.base_before)),event.size_before,json(hex32(event.base_after)),event.size_after,
                event.failed?status(event.failure_memory):"null");
        };
        std::ostringstream output;
        output<<"{\"format\":\"smbd-failure-context-v1\",\"build\":"<<json(__DATE__ " " __TIME__)
            <<",\"session_log\":"<<json(path_text(diagnostic_log()))<<",\"ram_bytes\":"<<ram.size()
            <<",\"heap_begin\":"<<json(hex32(heap_begin))<<",\"memory\":"<<status(memory_status())
            <<",\"memory_operation_count\":"<<memory_operations<<",\"memory_failure_count\":"<<memory_failure_count
            <<",\"texture_lock_count\":"<<texture_locks<<",\"mode_change_count\":"<<mode_changes
            <<",\"recent_memory_operations\":"<<events(memory_history,memory_operations,operation)
            <<",\"recent_memory_failures\":"<<events(memory_failures,memory_failure_count,operation)
            <<",\"recent_texture_locks\":"<<events(texture_history,texture_locks,[&](const TextureLock& event) {
                return std::format("{{\"tick\":{},\"callsite\":{},\"api\":{},\"resource\":{},\"mip\":{},\"output\":{},\"rectangle\":{},\"flags\":{},\"header_readable\":{},\"header_words\":{},\"helper_returned\":{},\"pitch\":{},\"pixels\":{}}}",
                    event.tick,json(hex32(event.callsite)),json(event.texture?"D3D_LockTexture":"D3D_LockSurface"),json(hex32(event.resource)),event.level,
                    json(hex32(event.output)),json(hex32(event.rectangle)),json(hex32(event.flags)),event.header_readable,words(event.header),event.completed,event.pitch,json(hex32(event.pointer)));
            })<<",\"recent_mode_changes\":"<<events(mode_history,mode_changes,[&](const ModeChange& event) {
                return std::format("{{\"tick\":{},\"mode\":{},\"scene\":{},\"menu\":{},\"party_selection\":{}}}",event.tick,event.state[0],event.state[1],event.state[2],event.state[3]);
            })<<",\"register_memory\":[";
        constexpr std::string_view names[]={"eax","ecx","edx","ebx","esp","ebp","esi","edi"};
        for(unsigned i=0;i<cpu.registers.size();++i) {
            if(i) output<<',';const auto address=cpu.registers[i];
            const auto bytes=address>=0x10000?diagnostic_bytes(address,160):Bytes{};
            output<<"{\"register\":"<<json(names[i])<<",\"address\":"<<json(hex32(address))<<",\"bytes\":"<<json(hex_bytes(bytes))<<'}';
        }
        const auto heap=diagnostic_word(0xA5FC84); // Original LocalAlloc's process heap slot at 3087D4.
        output<<"],\"sdk_heap\":{\"address\":"<<json(hex32(heap))<<",\"bytes\":"<<json(hex_bytes(diagnostic_bytes(heap,160)))<<"}}";
        return output.str();
    }
    void finish(Cpu& cpu,unsigned cleanup,std::optional<std::uint64_t> result=std::nullopt,bool wide=false) {
        cpu.eip=memory.load<std::uint32_t>(cpu.registers[esp]);
        cpu.registers[esp]+=4+cleanup;
        if(result) cpu.registers[eax]=static_cast<std::uint32_t>(*result);
        if(wide && result) cpu.registers[edx]=static_cast<std::uint32_t>(*result>>32);
    }
    // Only the scheduler may release a fiber. Waiters, asynchronous file
    // requests, handles and explicit references can outlive thread exit.
    void retire_threads() {
        reap_threads=false;
        for(std::size_t i=threads.size();i--;) {
            auto& thread=*threads[i];
            if(thread.state!=ThreadState::ended) continue;
            if(thread.fiber) {DeleteFiber(thread.fiber);thread.fiber=nullptr;}
            if(std::ranges::any_of(pending_io,[&](const auto& request){return request.active && request.issuer==&thread;})) continue;
            if(thread.stack) {release_allocation(thread.stack);thread.stack=thread.stack_size=0;}
            const auto address=thread.object;
            if(object_references[address] || std::ranges::any_of(handles,[&](const auto& h){return h.second.address==address;})) continue;
            if(current==&thread) current=nullptr;
            if(frame_thread==&thread) frame_thread=nullptr;
            objects.erase(address);object_references.erase(address);
            release_allocation(address&0x0FFFFFFF);
            threads.erase(threads.begin()+i);
            if(next_runnable>i) --next_runnable;
        }
    }
    Thread& create(std::uint32_t routine,std::uint32_t context,std::uint32_t system,std::uint32_t stack_size,
                   std::uint32_t tls_size,bool suspended,bool entry=false) {
        if(threads.size()>=64 && std::ranges::count_if(threads,[](const auto& t){return t->state!=ThreadState::ended;})>=64) throw NativeBoundary(current?current->cpu.eip:image.entry,"native thread limit exceeded");
        auto thread=std::make_unique<Thread>();
        thread->host=this; thread->routine=routine; thread->context=context; thread->system=system;
        thread->id=next_thread; next_thread+=4;
        thread->suspended=suspended; thread->suspend_count=suspended?1:0; thread->entry=entry;
        thread->stack_size=align_up(stack_size?stack_size:image.stack_commit,page);
        thread->stack=allocate(thread->stack_size,page,true,PAGE_READWRITE);
        const auto object_page=allocate(page,page,true,PAGE_READWRITE);
        if(!thread->stack || !object_page || tls_size+32>thread->stack_size) throw std::runtime_error("Cannot allocate a native guest thread");
        allocations.at(thread->stack).kind=AllocationKind::stack;
        static_assert(NativeThreadAbi::optional_callbacks+4<=NativeThreadAbi::tib);
        thread->object=object_page|0x80000000U; thread->tib=thread->object+NativeThreadAbi::tib; thread->tls_size=tls_size;
        memory.store<std::uint8_t>(thread->object,6);
        // StackBase includes the TLS reservation. The supplied original system
        // routine fills that reservation and its self-reference (0xE682C).
        const auto stack_base=thread->stack+thread->stack_size;
        const auto tls=stack_base-tls_size;
        memory.store<std::uint32_t>(thread->object+0x1C,stack_base);
        memory.store<std::uint32_t>(thread->object+0x20,thread->stack);
        memory.store<std::uint32_t>(thread->object+0x28,tls_size?tls:0);
        memory.store<std::uint8_t>(thread->object+NativeThreadAbi::priority,8);
        memory.store<std::uint8_t>(thread->object+NativeThreadAbi::base_priority,8);
        memory.store<std::uint8_t>(thread->object+NativeThreadAbi::suspend_count,suspended);
        memory.store<std::uint32_t>(thread->object+NativeThreadAbi::unique_thread,thread->id);
        memory.store<std::uint32_t>(thread->tib,UINT32_MAX);
        memory.store<std::uint32_t>(thread->tib+4,stack_base);
        memory.store<std::uint32_t>(thread->tib+8,thread->stack);
        memory.store<std::uint32_t>(thread->tib+0x18,thread->tib);
        memory.store<std::uint32_t>(thread->tib+NativeThreadAbi::current,thread->object);
        memory.store<std::uint32_t>(thread->tib+NativeThreadAbi::tls_current,thread->object);
        auto& cpu=thread->cpu;
        cpu.kernel=&services; cpu.clock=&clock; cpu.diagnostic=live?nullptr:&diagnostic;
        cpu.dispatcher_entered=&dispatcher_entered;
        cpu.aspect=static_cast<std::uint8_t>(host.aspect);
        cpu.unlimited_render_distance=host.unlimited_render_distance;
        cpu.preempt=[](Cpu& cpu) {
            auto& host=*static_cast<State*>(cpu.kernel->context);
            if(host.host.performance) host.host.performance->guest_sample(cpu.eip,host.current->id);
            if(!(cpu.flags&0x200) || host.memory.load<std::uint8_t>(cpu.fs_base+0x24)>1 ||
               std::chrono::steady_clock::now()<host.quantum_due) return;
            HostFloatingScope floating(cpu.floating);
            host.yield();
        };
        cpu.fs_base=thread->tib; cpu.fs_selector=0x30;
        cpu.cs_selector=8; cpu.ds_selector=cpu.ss_selector=16; cpu.gdt_base=gdt; cpu.gdt_limit=63;
        cpu.registers[esp]=(tls-16)&~15U;
        if(system) {
            memory.store<std::uint32_t>(cpu.registers[esp]+4,routine);
            memory.store<std::uint32_t>(cpu.registers[esp]+8,context);
        } else if(!entry) memory.store<std::uint32_t>(cpu.registers[esp]+4,context);
        memory.store<std::uint32_t>(cpu.registers[esp],return_sentinel);
        thread->fiber=CreateFiberEx(0,8*1024*1024,FIBER_FLAG_FLOAT_SWITCH,fiber_entry,thread.get());
        if(!thread->fiber) throw std::runtime_error("Cannot create a native thread fiber");
        objects.emplace(thread->object,Object{Object::Kind::thread,thread->object,thread.get(),{}});
        auto& result=*thread;
        threads.push_back(std::move(thread));
        return result;
    }
    static void WINAPI fiber_entry(void* parameter) {
        auto& thread=*static_cast<Thread*>(parameter);
        auto& host=*thread.host;
        reserve_diagnostic_stack();
        thread.state=ThreadState::running;
        try {
            if(host.stopping) throw ThreadExit{0xC0000120};
            invoke_native(thread.cpu,host.memory,thread.system?thread.system:thread.routine);
            if(thread.cpu.eip!=return_sentinel) throw NativeBoundary(thread.cpu.eip,"thread returned outside its original native entry");
            if(thread.entry) host.entry_returned=true;
            thread.exit_status=thread.cpu.registers[eax];
        } catch(const ThreadExit& exit) { thread.exit_status=exit.status; }
        catch(const GuestTrap& error) {
            if(!host.stopping) {
                host.boundary=error.what();
                // The game prints an assertion's message just before its INT3.
                if(error.vector==3 && !host.last_debug_print.empty()) host.boundary+="; "+host.last_debug_print;
            }
        }
        catch(const std::exception& error) { if(!host.stopping) host.boundary=error.what(); }
        thread.state=ThreadState::ended;
        host.memory.store<std::uint8_t>(thread.object+NativeThreadAbi::terminated,1);
        host.memory.store<std::uint32_t>(thread.object+NativeThreadAbi::exit_status,thread.exit_status);
        host.reap_threads=true;
        host.signal(thread.object);
        SwitchToFiber(host.scheduler);
        std::terminate();
    }
    void yield(ThreadState state=ThreadState::ready,std::uint32_t object=0,
               std::chrono::steady_clock::time_point due=std::chrono::steady_clock::time_point::max()) {
        if(memory.load<std::uint8_t>(current->tib+0x24)>1) throw NativeBoundary(current->cpu.eip,"a DPC attempted a blocking wait");
        current->state=state; current->wait_object=object; current->due=due;
        if(object) current->wait_kind=WaitKind::critical;
        {PerfScope scope(host.performance,PerfPhase::scheduler);SwitchToFiber(scheduler);}
        if(stopping) throw ThreadExit{0xC0000120};
        current->state=ThreadState::running;
        current->wait_kind=WaitKind::none;
    }
    void dispatcher(std::uint32_t address,unsigned type,unsigned size,std::uint32_t signal) {
        memory.access(address,size);
        memory.fill_elements<std::uint32_t>(address,0,size/4,false);
        memory.store<std::uint8_t>(address,static_cast<std::uint8_t>(type));
        memory.store<std::uint8_t>(address+2,static_cast<std::uint8_t>(size/4));
        memory.store<std::uint32_t>(address+4,signal);
        memory.store<std::uint32_t>(address+8,address+8); memory.store<std::uint32_t>(address+12,address+8);
    }
    std::chrono::steady_clock::time_point due_time(std::int64_t interval) {
        const auto now=std::chrono::steady_clock::now();
        std::uint64_t ticks;
        if(interval>0) {
            FILETIME time; GetSystemTimeAsFileTime(&time);
            const auto current_time=(static_cast<std::uint64_t>(time.dwHighDateTime)<<32)|time.dwLowDateTime;
            ticks=static_cast<std::uint64_t>(interval)>current_time?interval-current_time:0;
        } else ticks=0U-static_cast<std::uint64_t>(interval);
        const auto available=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::time_point::max()-now).count();
        return ticks>static_cast<std::uint64_t>(available)/100?std::chrono::steady_clock::time_point::max():
            now+std::chrono::nanoseconds(static_cast<std::int64_t>(ticks*100));
    }
    bool signalled(std::uint32_t address) {
        const auto type=memory.load<std::uint8_t>(address);
        if(type!=0 && type!=1 && type!=5 && type!=6 && type!=8 && type!=9)
            throw NativeBoundary(current?current->cpu.eip:image.entry,"unsupported guest dispatcher object type");
        return static_cast<std::int32_t>(memory.load<std::uint32_t>(address+4))>0;
    }
    void consume(std::uint32_t address) {
        const auto type=memory.load<std::uint8_t>(address);
        if(type==1 || type==9) memory.store<std::uint32_t>(address+4,0);
        else if(type==5) memory.store<std::uint32_t>(address+4,memory.load<std::uint32_t>(address+4)-1);
    }
    bool apc_ready(const Thread& thread) {
        return thread.alertable && !thread.apcs.empty() && !memory.load<std::uint8_t>(thread.tib+0x24);
    }
    void queue_apc(Thread& thread,std::uint32_t routine,std::uint32_t context,std::uint32_t status) {
        if(!routine || thread.state==ThreadState::ended) return;
        if(thread.apcs.size()>=1024) throw NativeBoundary(current?current->cpu.eip:image.entry,"native user APC queue exceeds 1024 callbacks");
        thread.apcs.push_back({routine,context,status});
    }
    void user_callback(Cpu& cpu,std::uint32_t routine,std::span<const std::uint32_t> arguments,bool caller_cleanup=false) {
        const auto saved=cpu;
        const auto bytes=0x100+static_cast<std::uint32_t>(arguments.size()*4);
        if(cpu.registers[esp]<current->stack+bytes) throw NativeBoundary(routine,"user callback exhausted its guest stack");
        const auto stack=cpu.registers[esp]-bytes;
        memory.store<std::uint32_t>(stack,return_sentinel);
        for(unsigned i=0;i<arguments.size();++i) memory.store<std::uint32_t>(stack+4+i*4,arguments[i]);
        cpu.registers[esp]=stack;cpu.floating.active=false;cpu.floating.host_context=nullptr;
        try {
            // Use the actual thread CPU so nested waits and native preemption
            // retain the callback's stack while it is running.
            invoke_native(cpu,memory,routine);
            if(cpu.eip!=return_sentinel || cpu.registers[esp]!=stack+4+(caller_cleanup?0:arguments.size()*4))
                throw NativeBoundary(routine,"user callback has an unexpected return convention");
        } catch(...) {cpu=saved;throw;}
        cpu=saved;
    }
    // Classic rolling sound. E9180 keeps its original state at 765708 and
    // 581620; classic voices leave its handles at -1, which every sound call
    // it makes (E3C60, E34A0) ignores.
    static State* running(const Cpu& cpu) {
        if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=dispatch_kernel<255>) return nullptr;
        return static_cast<State*>(cpu.kernel->context);
    }
    bool rolling_started(std::uint32_t player) const {return memory.load<std::uint32_t>(0x765708+8*player)!=0;}
    std::optional<std::uint8_t> background_light_update;
    ClassicRolling* rolling_voices() {
        if(!audio) return nullptr;
        if(!classic_rolling) {
            if(!disc) throw std::runtime_error("Classic rolling sound requires the mounted game disc");
            classic_rolling=std::make_unique<ClassicRolling>(*disc);
        }
        return classic_rolling.get();
    }
    double rolling_doppler(std::uint32_t request) {
        std::array<std::byte,32> curve;
        std::memcpy(curve.data(),memory.access(0x58174C,curve.size()),curve.size());
        return rolling_curve(curve,static_cast<float>(std::min(request&0xFFU,127U)));
    }
    std::uint32_t rolling_mode(std::uint32_t player) {
        if(player>=rolling_players.size()) return 0;
        auto& roll=rolling_players[player];roll.idle=0;
        if(!rolling_started(player)) {
            // A sound reset can clear the started flag without a stop request.
            if(classic_rolling && audio) classic_rolling->release(*audio,player);
            roll.classic=host.classic_rolling_sound;
        } else if(roll.classic!=host.classic_rolling_sound) return 2; // Stop with the controller that started.
        return roll.classic?1:0;
    }
    void rolling_layer(std::uint32_t player,std::uint32_t layer,std::uint32_t volume,std::uint32_t request,bool start) {
        if(player>=rolling_players.size() || layer>=ClassicRolling::layers) return;
        auto* voices=rolling_voices();
        if(!voices) return;
        const auto doppler=rolling_doppler(request);
        const auto level=static_cast<std::int8_t>(request>>8);
        if(start) voices->start(*audio,player,layer,volume&0xFFU,level,doppler);
        else voices->update(*audio,player,layer,volume&0xFFU,level,doppler);
    }
    void rolling_stop(std::uint32_t player) {
        if(classic_rolling && audio && player<rolling_players.size()) classic_rolling->release(*audio,player);
    }
    void rolling_tick() {
        if(!audio) return;
        // Decode the recordings at a frame boundary once enabled, rather than
        // inside the first ball update that needs them.
        if(!classic_rolling) {if(host.classic_rolling_sound && disc) rolling_voices();return;}
        // 8C330 skips ball updates during the Story pause, and other modes can
        // stop calling E9180 entirely. A rolling ball is refreshed at least
        // every eighth tick, so send the game's own zero-speed stop once those
        // refreshes cease.
        const bool paused=(memory.load<std::uint8_t>(0x892114)&0xA)!=0;
        for(std::uint32_t player=0;player<rolling_players.size();++player) {
            if(!classic_rolling->active(player)) continue;
            if(!paused && host.classic_rolling_sound && ++rolling_players[player].idle<=12) continue;
            if(rolling_started(player)) {
                const std::array arguments{player,0U,0U};
                user_callback(current->cpu,0xE9180,arguments,true);
            }
            classic_rolling->release(*audio,player);
        }
    }
    bool deliver_apcs() {
        auto& thread=*current;
        if(!apc_ready(thread)) return false;
        AlertableWait inactive(thread,false);
        unsigned delivered=0;
        while(!thread.apcs.empty()) {
            if(++delivered>1024) throw NativeBoundary(thread.cpu.eip,"user APC delivery exceeded its bounded work limit");
            const auto apc=thread.apcs.front();thread.apcs.pop_front();
            const std::array arguments{apc.context,apc.status,0U};
            user_callback(thread.cpu,apc.routine,arguments);++apcs_delivered;
        }
        return true;
    }
    std::optional<std::uint32_t> take_wait(std::span<const std::uint32_t> objects,bool all) {
        for(std::uint32_t i=0;i<objects.size();++i) {
            if(signalled(objects[i])) {
                if(!all) {consume(objects[i]);return i;}
            } else if(all) return std::nullopt;
        }
        if(!all) return std::nullopt;
        for(auto object:objects) consume(object);
        return 0;
    }
    void resolve_waits(std::chrono::steady_clock::time_point now,std::uint32_t event=0,int increment=0) {
        for(auto* wait:object_waiters) {
            if(wait->result) continue;
            if(apc_ready(wait->thread)) wait->result=0xC0;
            else if(wait->thread.due<=now) wait->result=timeout;
            else {
                wait->result=take_wait(wait->objects,wait->all);
                // KeSetEvent's increment applies only to a waiter released by
                // this signal. Timeouts and APCs must not raise the priority.
                if(wait->result && increment>0 && (wait->all?std::ranges::contains(wait->objects,event):wait->objects[*wait->result]==event)) {
                    const auto object=wait->thread.object;
                    const int base=memory.load<std::uint8_t>(object+NativeThreadAbi::base_priority);
                    const int priority=std::min(15,base+std::min(15,increment));
                    if(!memory.load<std::uint8_t>(object+NativeThreadAbi::disable_boost) &&
                       priority>memory.load<std::uint8_t>(object+NativeThreadAbi::priority)) {
                        memory.store<std::uint8_t>(object+NativeThreadAbi::priority,static_cast<std::uint8_t>(priority));
                        wait->thread.boosted=true;
                    }
                }
            }
            if(wait->result) wait->thread.state=ThreadState::ready;
        }
    }
    void signal(std::uint32_t address,std::uint32_t value=1,int increment=0) {
        memory.store<std::uint32_t>(address+4,value);
        if(value && !object_waiters.empty()) resolve_waits(std::chrono::steady_clock::now(),address,increment);
    }
    std::uint32_t allocate_object() {
        // File, event, semaphore and link objects fit in 128-byte slots. Giving
        // each cached file its own 4 KiB page exhausted the game's 64 MiB RAM.
        auto found=std::ranges::find_if(object_pages,[](const auto& entry) {return entry.second!=UINT32_MAX;});
        if(found==object_pages.end()) {
            const auto base=allocate(page,page,true,PAGE_READWRITE);
            if(!base) return 0;
            found=object_pages.emplace(base,0).first;
        }
        const auto slot=std::countr_zero(~found->second);
        found->second|=1U<<slot;
        const auto address=found->first+slot*128;
        std::memset(memory.access(address,128),0,128);
        return address;
    }
    void release_object(std::uint32_t address) {
        if(!objects.contains(address) || object_references[address]) return;
        if(objects.at(address).kind==Object::Kind::thread) {reap_threads=true;return;}
        if(std::ranges::any_of(handles,[&](const auto& pair) {return pair.second.address==address;})) return;
        const auto physical=address&0x0FFFFFFF;
        const auto pooled=object_pages.find(physical&~(page-1));
        if(pooled==object_pages.end()) release_allocation(physical);
        else {
            pooled->second&=~(1U<<((physical&(page-1))/128));
            if(!pooled->second) {release_allocation(pooled->first);object_pages.erase(pooled);}
        }
        if(const auto& file=objects.at(address).file;file && file->delete_on_close)
            volumes.at(partition_id(file->path))={};
        objects.erase(address); object_references.erase(address);
    }
    std::uint32_t dispatcher_owner(std::uint32_t address) const {
        if(objects.contains(address)) return address;
        // Waits on file handles use FILE_OBJECT.Event, not the object's base.
        if(address>=0x38) if(const auto file=objects.find(address-0x38);
            file!=objects.end() && file->second.kind==Object::Kind::file) return file->first;
        return 0;
    }
    std::uint32_t wait(std::span<const std::uint32_t> addresses,bool all,std::uint32_t timeout_pointer,bool alertable) {
        if(addresses.empty() || addresses.size()>64) return invalid_parameter;
        if(all) for(unsigned i=0;i<addresses.size();++i) for(unsigned j=0;j<i;++j) if(addresses[i]==addresses[j]) return invalid_parameter;
        AlertableWait mode(*current,alertable);
        const auto due=timeout_pointer?due_time(std::bit_cast<std::int64_t>(memory.load<std::uint64_t>(timeout_pointer))):
            std::chrono::steady_clock::time_point::max();
        struct References {
            State& host; std::array<std::uint32_t,64> owners{};
            ~References() { for(auto address:owners) if(address) {
                --host.object_references.at(address); host.release_object(address);
            }}
        } references{*this};
        for(unsigned i=0;i<addresses.size();++i) if(const auto owner=dispatcher_owner(addresses[i])) {
            ++object_references[owner];references.owners[i]=owner;
        }
        // A signalled object satisfies the wait before pending user APCs run.
        if(alertable) dispatch_io();
        if(const auto result=take_wait(addresses,all)) return *result;
        if(alertable && deliver_apcs()) return 0xC0;
        if(std::chrono::steady_clock::now()>=due) return timeout;
        ObjectWait pending{*current,addresses,all,{}};
        {
            object_waiters.push_back(&pending);
            struct Registration {
                std::vector<ObjectWait*>& queue;ObjectWait* wait;
                ~Registration() {std::erase(queue,wait);}
            } registration{object_waiters,&pending};
            current->wait_kind=WaitKind::objects; yield(ThreadState::waiting,0,due);
        }
        if(pending.result==0xC0) deliver_apcs();
        return pending.result.value();
    }
    bool queue_dpc(std::uint32_t address,std::uint32_t arg1,std::uint32_t arg2) {
        memory.access(address,28);
        if(memory.load<std::uint8_t>(address+2)) return false;
        if(dpcs.size()>=1024) throw NativeBoundary(current?current->cpu.eip:image.entry,"DPC queue limit exceeded");
        memory.store<std::uint32_t>(address+20,arg1); memory.store<std::uint32_t>(address+24,arg2);
        memory.store<std::uint8_t>(address+2,1); dpcs.push_back(address); return true;
    }
    void dispatch_timers() {
        const auto now=std::chrono::steady_clock::now();
        for(auto item=timers.begin();item!=timers.end();) {
            auto& timer=item->second; const auto address=item->first;
            if(timer.due>now) {++item;continue;}
            signal(address);
            if(timer.dpc) queue_dpc(timer.dpc,0,0);
            if(timer.period) {timer.due=now+std::chrono::milliseconds(timer.period);++item;}
            else {memory.store<std::uint8_t>(address+3,0);item=timers.erase(item);}
        }
    }
    void dispatch_dpcs(Thread& thread) {
        current=&thread;
        while(!dpcs.empty()) {
            const auto address=dpcs.front(); dpcs.pop_front(); memory.store<std::uint8_t>(address+2,0);
            auto callback=thread.cpu; callback.floating.active=false; callback.floating.host_context=nullptr;
            callback.registers[esp]-=64;
            const auto stack=callback.registers[esp];
            memory.store<std::uint32_t>(stack,return_sentinel); memory.store<std::uint32_t>(stack+4,address);
            for(unsigned i=0;i<3;++i) memory.store<std::uint32_t>(stack+8+i*4,memory.load<std::uint32_t>(address+16+i*4));
            const auto prior=memory.load<std::uint8_t>(thread.tib+0x24); memory.store<std::uint8_t>(thread.tib+0x24,2);
            try {
                invoke_native(callback,memory,memory.load<std::uint32_t>(address+12));
                if(callback.eip!=return_sentinel) throw NativeBoundary(callback.eip,"DPC returned outside its native continuation");
            } catch(...) {memory.store<std::uint8_t>(thread.tib+0x24,prior);throw;}
            memory.store<std::uint8_t>(thread.tib+0x24,prior);
        }
    }
    void dispatch_video(std::chrono::steady_clock::time_point now) {
        if(!host.vblank_callback_slot) return;
        const auto ns=static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now-video_started).count());
        const auto ticks=(ns/1000000000)*60+(ns%1000000000)*60/1000000000;
        if(ticks==video_ticks) return;
        video_ticks=ticks;
        if(graphics_initialized) memory.store<std::uint32_t>(0x0032B6B0+0x1DC0,1);
        const auto routine=memory.load<std::uint32_t>(host.vblank_callback_slot);
        if(!routine) return;
        for(auto& thread:threads) {
            if(thread->state==ThreadState::ended || thread->suspended || !(thread->cpu.flags&0x200) ||
               memory.load<std::uint8_t>(thread->tib+0x24)>1) continue;
            current=thread.get();
            auto callback=thread->cpu;callback.preempt=nullptr;
            callback.floating.active=false;callback.floating.host_context=nullptr;
            callback.registers[esp]-=64;
            const auto stack=callback.registers[esp],data=stack+32;
            memory.store<std::uint32_t>(stack,return_sentinel);memory.store<std::uint32_t>(stack+4,data);
            memory.store<std::uint32_t>(data,static_cast<std::uint32_t>(ticks));
            memory.store<std::uint32_t>(data+4,static_cast<std::uint32_t>(gpu?gpu->stats().flips:host.frames?host.frames():0));
            memory.store<std::uint32_t>(data+8,0);
            const auto prior=memory.load<std::uint8_t>(thread->tib+0x24);memory.store<std::uint8_t>(thread->tib+0x24,2);
            try {
                invoke_native(callback,memory,routine);
                if(callback.eip!=return_sentinel || callback.registers[esp]!=stack+4)
                    throw NativeBoundary(callback.eip,"vertical-blank callback has an unexpected ABI");
            } catch(...) {memory.store<std::uint8_t>(thread->tib+0x24,prior);throw;}
            memory.store<std::uint8_t>(thread->tib+0x24,prior);
            ++vblank_callbacks;return;
        }
    }
    void clock_data() {
        const auto ms=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-started).count();
        memory.store<std::uint32_t>(tick_address,static_cast<std::uint32_t>(ms));
    }
    bool movie_sync() const {
        return memory.load<std::uint32_t>(0x756080) && memory.load<std::uint8_t>(0x756088);
    }
    unsigned render_rate() const {
        if(movie_sync()) return 60;
        const auto rate=host.refresh_rate?host.refresh_rate():60U;
        return rate?std::max(60U,rate):0;
    }
    void begin_frame(std::uint32_t loop) {
        frame_restore_motion(memory);
        const auto now=FrameClock::Clock::now();
        const auto mode=memory.load<std::uint32_t>(0x6C9364);
        const auto scene=memory.load<std::uint16_t>(0x6C9288);
        const bool reset=!in_frame_loop || mode!=timing_mode || scene!=timing_scene || loop!=frame_loop;
        in_frame_loop=true;frame_thread=current;frame_loop=loop;
        if(reset) {frame_debt=logic_fraction=0;source_clock={};++timing_epochs;stage_expected=UINT32_MAX;stage_groups=0;goal_crossings={};reset_frame_history();}
        const auto rate=render_rate();
        double delta=1;
        if(!reset && (rate!=60 || (frame_display_paced && !movie_sync()))) {
            frame_debt+=std::chrono::duration<double>(now-frame_started).count()*60;
            frame_debt=std::min(frame_debt,double(FrameClock::backlog_ticks));
            delta=std::min(1.0,frame_debt);frame_debt-=delta;
        }
        frame_started=now;timing_mode=mode;timing_scene=scene;
        const auto previous_phase=static_cast<float>(logic_fraction);
        logic_fraction+=delta;
        const bool tick=logic_fraction>=1-1e-9;
        if(tick) logic_fraction=std::max(0.0,logic_fraction-1);
        if(tick) presentation_count=0;
        advance_frame_step(static_cast<float>(delta),static_cast<float>(logic_fraction),tick);
        // Utility swaps can reset the temporary FrameStep without resetting
        // the scene clock. Its retained phase is the authoritative boundary.
        frame_step.previous_phase=previous_phase;
        if(tick) rolling_tick();
    }
    void draw_menu_layout(Cpu& cpu,std::uint32_t entry,bool record) {
        if(entry) {
            const auto layout=std::ranges::find(frame_presentations,entry,&FramePresentation::entry);
            if(layout==frame_presentations.end()) throw NativeBoundary(entry,"unknown frame presentation");
            if(record) {
                if(presentation_count==presentations.size()) throw NativeBoundary(entry,"frame presentation capacity exhausted");
                auto& saved=presentations[presentation_count++];saved.layout=&*layout;
                saved.registers=cpu.registers;saved.flags=cpu.flags;
                const auto size=layout->frame_bytes?layout->frame_bytes:layout->argument_bytes;
                std::memcpy(saved.frame.data(),memory.access(cpu.registers[esp]+(layout->frame_bytes?0:4),size),size);
            } else {
                const auto& saved=presentations[presentation_replay];
                if(saved.layout!=&*layout) throw NativeBoundary(entry,"drawing continuation has another controller state");
                const auto stack=cpu.registers[esp];cpu.registers=saved.registers;cpu.registers[esp]=stack;cpu.flags=saved.flags;
                std::memcpy(memory.access(stack,layout->frame_bytes),saved.frame.data(),layout->frame_bytes);
            }
            return;
        }
        // Preserve call order, including a controller's custom panel followed
        // by the common menu labels. Multiple players may submit HUDs as well.
        const auto saved=cpu.registers;const auto flags=cpu.flags,pc=cpu.eip;
        if(presentation_count && saved[esp]<current->stack+0x708) throw NativeBoundary(cpu.eip,"frame presentation exhausted its guest stack");
        const auto stack=saved[esp]-0x400;
        for(presentation_replay=0;presentation_replay<presentation_count;++presentation_replay) {
            const auto& job=presentations[presentation_replay];
            memory.store<std::uint32_t>(stack,return_sentinel);
            cpu.registers=job.layout->frame_bytes?saved:job.registers;cpu.flags=job.flags;
            cpu.registers[esp]=stack;cpu.eip=0;
            if(!job.layout->frame_bytes) std::memcpy(memory.access(stack+4,job.layout->argument_bytes),job.frame.data(),job.layout->argument_bytes);
            invoke_native(cpu,memory,job.layout->entry);
            if(cpu.eip!=return_sentinel || cpu.registers[esp]!=stack+4)
                throw NativeBoundary(job.layout->entry,"original frame presentation has an unexpected ABI");
        }
        cpu.registers=saved;cpu.flags=flags;cpu.eip=pc;
    }
    bool take_goal(Cpu& cpu,std::uint32_t query) {
        if(sampling_goals) return false;
        const auto ball=cpu.registers[ecx];
        if(ball<0x738DF0 || (ball-0x738DF0)%0x1B0 || (ball-0x738DF0)/0x1B0>=goal_crossings.size()) return false;
        const bool primary=query==0x12F30;
        auto& crossing=goal_crossings[(ball-0x738DF0)/0x1B0][primary?0:1];
        if(!crossing.pending) return false;
        const auto state=memory.load<std::uint8_t>(ball+3);
        if(state!=4 && state!=8 && state!=10 && state!=32) {crossing={};return false;}
        memory.store<std::uint32_t>(memory.load<std::uint32_t>(cpu.registers[esp]+4),crossing.goal);
        if(primary) {
            memory.store<std::uint32_t>(memory.load<std::uint32_t>(cpu.registers[esp]+8),crossing.group);
            memory.store<std::uint8_t>(memory.load<std::uint32_t>(cpu.registers[esp]+12),crossing.type);
        }
        crossing.pending=false;finish(cpu,0,1);return true;
    }
    void sample_goals(Cpu& cpu) {
        // A live sweep covers the entire committed tick. Only replay has
        // independently sampled segments between ticks.
        const auto saved=cpu.registers;const auto flags=cpu.flags,pc=cpu.eip;
        if(saved[esp]<current->stack+0x100) throw NativeBoundary(0x13180,"goal query exhausted its guest stack");
        const auto stack=saved[esp]-0x100;
        struct Sampling {bool& flag;~Sampling(){flag=false;}} sampling{sampling_goals};sampling_goals=true;
        for(unsigned i=0;i<goal_crossings.size();++i) {
            const auto ball=0x738DF0+i*0x1B0;
            const auto state=memory.load<std::uint8_t>(ball+3);
            const bool replay=state==8 || state==10;
            auto& crossings=goal_crossings[i];
            const auto active=memory.load<std::uint8_t>(ball);
            if(!active || active==4 || (state!=4 && state!=32 && !replay)) {crossings={};continue;}
            for(unsigned kind=0;kind<2;++kind) {
                auto& crossing=crossings[kind];
                // Replay metadata can already carry the goal flag before its
                // interpolated position crosses the plane. INFO still needs
                // that geometric crossing to start the replay celebration.
                if((!replay && !frame_step.logic) || crossing.pending || (!replay && !kind && (memory.load<std::uint32_t>(ball+0x98)&0x100))) continue;
                // 13D66..13D82: ECX=ball, three caller-cleaned output pointers
                // for goal ID, animation group and one-byte goal type. The
                // separate 13CEB query uses ECX and only the goal-ID pointer.
                const auto query=native_goal_queries[kind];
                memory.store<std::uint32_t>(stack,return_sentinel);
                memory.store<std::uint32_t>(stack+4,stack+20);
                memory.store<std::uint32_t>(stack+8,stack+24);
                memory.store<std::uint32_t>(stack+12,stack+28);
                cpu.registers[esp]=stack;cpu.registers[ecx]=ball;
                invoke_native(cpu,memory,query);
                if(cpu.eip!=return_sentinel || cpu.registers[esp]!=stack+4)
                    throw NativeBoundary(query,"original goal query has an unexpected ABI");
                if(cpu.registers[eax]) crossing={true,memory.load<std::uint32_t>(stack+20),kind?0:memory.load<std::uint32_t>(stack+24),kind?std::uint8_t{}:memory.load<std::uint8_t>(stack+28)};
            }
        }
        cpu.registers=saved;cpu.flags=flags;cpu.eip=pc;
    }
    void sample_stage_time(Cpu& cpu) {
        const auto count=memory.load<std::uint32_t>(0x72FF80);
        const bool advance=!(memory.load<std::uint8_t>(0x72FF9C)&5);
        // 811A8 reads before 81243 increments. Only extrapolate between
        // rule calls. A reset or a paused counter must never inherit drift.
        if(frame_step.logic || count!=stage_expected) stage_time=static_cast<std::int32_t>(count);
        else if(advance) stage_time=double(static_cast<std::int32_t>(count))-1+frame_step.phase;
        stage_expected=count+(advance && frame_step.logic?1U:0U);
        cpu.floating.xmm[0][0]=std::bit_cast<std::uint32_t>(static_cast<float>(stage_time));
    }
    void sample_stage_group_time(Cpu& cpu) {
        // The game has already placed the exact (possibly replay-derived)
        // clock in XMM2. Never replace that sample at a simulation boundary.
        if(frame_step.logic || ((memory.load<std::uint32_t>(0x6C7D00)&0x100) && memory.load<std::uint8_t>(0x477E20))) return;
        const auto groups=memory.load<std::uint32_t>(0x72FF78);
        const auto count_groups=memory.load<std::uint32_t>(memory.load<std::uint32_t>(0x730130)+8);
        if(groups!=stage_groups || count_groups!=stage_group_count) {
            if(count_groups>4096) throw NativeBoundary(0x7F5E2,"stage animation group count exceeds its bound");
            stage_group_count=count_groups;stage_groups=groups;
        }
        const auto group=cpu.registers[esi];
        if(group<stage_groups || (group-stage_groups)%0xA4 || (group-stage_groups)/0xA4>=stage_group_count)
            throw NativeBoundary(0x7F5E2,"stage animation clock is outside its group array");
        constexpr int speeds[]={1,0,-1,2,-2,0,0,0};
        const auto speed=memory.load<std::uint8_t>(0x72FF9C)&5?0:speeds[memory.load<std::uint32_t>(group)&7];
        const auto time=static_cast<std::int32_t>(memory.load<std::uint32_t>(group+4))+double(frame_step.phase)*speed;
        const auto hz=std::bit_cast<float>(memory.load<std::uint32_t>(0x6C7F48));
        cpu.floating.xmm[2][0]=std::bit_cast<std::uint32_t>(static_cast<float>(time/hz));
    }
    void wait_frame(Cpu& cpu) {
        // The original common frame wrapper serves gameplay, movies, menus,
        // loading and party games. Its video-counter spin is lowered to this
        // cooperative producer wait; video callbacks retain their own clock.
        const auto mode=memory.load<std::uint32_t>(0x6C9364);
        const auto scene=memory.load<std::uint16_t>(0x6C9288);
        frame_thread=current;
        if(!in_frame_loop && (mode!=timing_mode || scene!=timing_scene)) {source_clock={};++timing_epochs;}
        if(!in_frame_loop) {timing_mode=mode;timing_scene=scene;}
        // Baseball waits directly at the end of its private loop.
        const auto frame_return=frame_loop==0x233DE8U?0x233E49U:0x66E7DU;
        const bool main_frame=in_frame_loop && memory.load<std::uint32_t>(cpu.registers[esp])==frame_return;
        const bool movie=movie_sync();
        // Start playback with a fresh epoch, excluding time spent prebuffering.
        if(movie!=movie_pacing) {source_clock={};movie_pacing=movie;++timing_epochs;}
        const bool display_paced=main_frame && !movie && host.display_paced && host.display_paced();
        if(main_frame) frame_display_paced=display_paced;
        if(display_paced) source_clock={};
        else {
            const auto now=FrameClock::Clock::now();source_clock.due(main_frame?render_rate():60,now);
            if(!movie) source_clock.limit_backlog(now);
            source_clock.advance(now);
            // Movies retain overdue slots so that a costly decoded frame can
            // use the following frame's budget without losing movie ticks.
            while(FrameClock::Clock::now()<source_clock.next()) yield(ThreadState::waiting,0,source_clock.next());
        }
        timing_finished=FrameClock::Clock::now();if(!simulation_steps) timing_started=timing_finished;
        if(main_frame && !display_paced && render_rate()!=60) source_clock.discard_overrun(timing_finished);
        if(!main_frame || frame_step.logic) ++simulation_steps;
        if(!main_frame || frame_step.logic) record_mode();
        if(in_frame_loop && !main_frame) {frame_started=timing_finished;frame_step={};}
        if(display_paced) yield(); // Poll events, timers and I/O between display-paced frames.
    }
    std::string counted_string(std::uint32_t address) {
        if(!address) return {};
        const auto length=memory.load<std::uint16_t>(address),maximum=memory.load<std::uint16_t>(address+2);
        if(length>maximum) throw NativeBoundary(current->cpu.eip,"invalid counted guest string");
        if(!length) return {};
        const auto data=memory.load<std::uint32_t>(address+4);
        std::string result(reinterpret_cast<const char*>(memory.access(data,length)),length);
        if(result.find('\0')!=std::string::npos) throw NativeBoundary(current->cpu.eip,"embedded zero in guest object name");
        return result;
    }
    std::optional<std::string> object_name(std::uint32_t attributes,bool resolve=true) {
        if(!attributes) return std::nullopt;
        auto result=counted_string(memory.load<std::uint32_t>(attributes+4));
        const auto root=memory.load<std::uint32_t>(attributes);
        // Xbox ObDosDevicesDirectory() is the namespace handle -3, also
        // written by the original CreateFileA wrapper at E0A95.
        if(!result.starts_with('\\') && root==0xFFFFFFFDU) result="\\??\\"+result;
        else if(!result.starts_with('\\') && root) {
            const auto found=handles.find(root);
            if(found==handles.end() || found->second.kind!=Object::Kind::file || !found->second.file->entry.directory()) return std::nullopt;
            result=found->second.file->path+'\\'+result;
        }
        if(!result.starts_with('\\') && result.size()>=2 && result[1]==':') result="\\??\\"+result;
        for(auto& ch:result) if(ch=='/') ch='\\';
        const auto separators=[&] {
            result.erase(std::unique(result.begin(),result.end(),[](char a,char b){return a=='\\' && b=='\\';}),result.end());
        };
        separators();
        if(resolve) for(unsigned iteration=0;iteration<16;++iteration) {
            bool changed=false;
            const auto key=folded(result);
            for(const auto& [name,target]:links) if(key==name || (key.starts_with(name) && key.size()>name.size() && key[name.size()]=='\\')) {
                result=target+result.substr(name.size());separators();changed=true;break;
            }
            if(!changed) return result;
        }
        else return result;
        throw NativeBoundary(current->cpu.eip,"cyclic guest symbolic links");
    }
    std::optional<std::string> disc_path(std::string_view name) {
        constexpr std::string_view root="\\DEVICE\\CDROM0";
        const auto key=folded(name);
        if(key==root) return "";
        if(!key.starts_with(root) || key.size()<=root.size() || key[root.size()]!='\\') return std::nullopt;
        auto relative=std::string(name.substr(root.size()+1));
        if(relative.ends_with('\\')) relative.pop_back();
        std::size_t start=0;
        while(start<relative.size()) {
            const auto end=relative.find('\\',start);
            const auto part=std::string_view(relative).substr(start,end==std::string::npos?relative.size()-start:end-start);
            if(part.empty() || part=="." || part==".." || part.find(':')!=std::string_view::npos) return std::nullopt;
            if(end==std::string::npos) break;
            start=end+1;
        }
        return relative;
    }
#ifndef _WIN32
    // FATX ignores ASCII case. On a miss, reuse the only matching spelling.
    // Picking the first of several matches could overwrite the wrong save.
    std::filesystem::path match_guest_case(const std::filesystem::path& parent,std::string_view name) {
        const auto key=folded(name);
        std::filesystem::path match;
        std::error_code error;
        unsigned count=0;
        for(std::filesystem::directory_iterator entry(parent,error),end;!error && entry!=end;entry.increment(error)) {
            if(++count>max_directory_entries) throw NativeBoundary(current->cpu.eip,"native directory exceeds its bound");
            if(!std::ranges::equal(entry->path().filename().native(),key,{},path_character)) continue;
            if(!match.empty()) throw NativeBoundary(current->cpu.eip,std::format("ambiguous writable filename: {} and {}",
                path_text(match),path_text(entry->path())));
            match=entry->path();
        }
        // The utility drive resolves its title before creating the cache root.
        if(error && error!=std::errc::no_such_file_or_directory)
            throw NativeBoundary(current->cpu.eip,std::format("cannot list {}: {}",path_text(parent),error.message()));
        return match;
    }
#endif
    struct Volume {
        static constexpr std::uint64_t units(std::uint64_t bytes) {return bytes/16384+(bytes%16384!=0);}
        std::uint64_t capacity=0,used=0;
        std::map<std::filesystem::path,std::uint64_t> allocations;
        void update(const std::filesystem::path& path,std::uint64_t count) {
            auto& previous=allocations[path];
            used=used-previous+count;previous=count;
            if(!count) allocations.erase(path);
        }
        std::uint64_t available() const {return capacity-std::min(capacity,used);}
        bool fits(const std::filesystem::path& path,std::uint64_t bytes) const {
            const auto found=allocations.find(path);
            return units(bytes)<=available()+(found==allocations.end()?0:found->second);
        }
    };
    std::array<Volume,6> volumes;
    static unsigned partition_id(std::string_view name) {
        // Only called after writable_path has validated the partition.
        return name[std::string_view("\\Device\\Harddisk0\\Partition").size()]-'0';
    }
    Volume& volume(std::string_view name) {
        const auto index=partition_id(name);
        auto& usage=volumes.at(index);
        if(usage.capacity) return usage;
        const auto root=index==1?user_root:user_root/"CACHE"/("PARTITION"+std::to_string(index));
        // Read directory metadata once. Thereafter each native write updates
        // the affected entry, including reservations beyond logical EOF.
        Volume initial;
        initial.capacity=Volume::units(index==1?0x131F00000ULL:0x2EE00000ULL);
        if(!std::filesystem::exists(root)) {usage=std::move(initial);return usage;}
        for(auto it=std::filesystem::recursive_directory_iterator(root);it!=std::filesystem::recursive_directory_iterator{};++it) {
            const auto& path=it->path();
            if((index==1 && !it.depth() && (path.filename()=="CACHE" || path.filename()=="storage.key")) ||
                (GetFileAttributesW(path.c_str())&FILE_ATTRIBUTE_REPARSE_POINT)) {
                it.disable_recursion_pending();continue;
            }
            if(it->is_directory()) initial.update(path,1);
            else if(it->is_regular_file()) initial.update(path,Volume::units(it->file_size()));
        }
        usage=std::move(initial);
        return usage;
    }
    void update_allocation(const OpenFile& file) {
        FILE_STANDARD_INFO info{};
        if(!GetFileInformationByHandleEx(file.native,FileStandardInfo,&info,sizeof(info))) {
            volumes.at(partition_id(file.path))={};
            return;
        }
        volume(file.path).update(file.host_path,info.Directory?1:Volume::units(std::max(info.AllocationSize.QuadPart,info.EndOfFile.QuadPart)));
    }
    std::optional<std::filesystem::path> writable_path(std::string_view name) {
        constexpr std::string_view root="\\DEVICE\\HARDDISK0\\PARTITION";
        const auto key=folded(name);
        if(!key.starts_with(root) || key.size()<root.size()+1) return std::nullopt;
        const auto partition=key[root.size()];
        if(partition!='1' && (partition<'3' || partition>'5')) return std::nullopt;
        const auto prefix_size=root.size()+1;
        if(key.size()>prefix_size && key[prefix_size]!='\\') return std::nullopt;
        auto path=user_root;
        auto resolve=[&](std::string_view part={}) {
            if(!part.empty()) path/=part;
            auto attributes=GetFileAttributesW(path.c_str());
#ifndef _WIN32
            if(!part.empty() && attributes==INVALID_FILE_ATTRIBUTES && GetLastError()==ERROR_FILE_NOT_FOUND) {
                auto match=match_guest_case(path.parent_path(),part);
                if(!match.empty()) {
                    path=std::move(match);
                    attributes=GetFileAttributesW(path.c_str());
                }
            }
#endif
            return attributes==INVALID_FILE_ATTRIBUTES || !(attributes&FILE_ATTRIBUTE_REPARSE_POINT);
        };
        if(!resolve()) throw NativeBoundary(current->cpu.eip,"native storage root is a reparse point");
        if(partition!='1') {
            path/="CACHE";if(!resolve()) throw NativeBoundary(current->cpu.eip,"native cache root is a reparse point");
            path/="PARTITION"+std::string(1,partition);if(!resolve()) throw NativeBoundary(current->cpu.eip,"native cache partition is a reparse point");
        }
        std::size_t start=prefix_size+1;
        while(start<name.size()) {
            const auto end=name.find('\\',start);
            const auto part=name.substr(start,end==std::string_view::npos?name.size()-start:end-start);
            if(part.empty() || part=="." || part==".." || part.ends_with('.') || part.ends_with(' ') ||
               part.find_first_of(":*?\"<>|")!=std::string_view::npos) return std::nullopt;
            if(std::ranges::any_of(part,[](unsigned char ch) {return ch<32 || ch>126;}))
                throw NativeBoundary(current->cpu.eip,"non-ASCII writable filename requires an explicit guest encoding");
            const auto base=folded(part.substr(0,part.find('.')));
            if(base=="CON" || base=="PRN" || base=="AUX" || base=="NUL" ||
                (base.size()==4 && (base.starts_with("COM") || base.starts_with("LPT")) && base[3]>='1' && base[3]<='9')) return std::nullopt;
            if(!resolve(part)) throw NativeBoundary(current->cpu.eip,"writable guest path crosses a reparse point");
            if(end==std::string_view::npos) break;
            start=end+1;
        }
        return path;
    }
    void complete_feedback() {
        if(!pending_feedback) return;
        for(auto& pad:input_handles) if(pad.feedback) {
            memory.store<std::uint32_t>(pad.feedback,success);
            if(pad.event) {
                signal(pad.event);
                --object_references.at(pad.event);release_object(pad.event);
            }
            pad.feedback=pad.event=0;--pending_feedback;
        }
    }
    void update_input() {
        complete_feedback();
        if(!input) {
            input=host.input;
            if(!input) {owned_input=std::make_unique<Input>();input=owned_input.get();}
        }
        input->update();
        constexpr std::uint32_t gamepad_type=0x0034148C;
        const auto mask=input->connected(),previous=memory.load<std::uint32_t>(gamepad_type);
        // Report physical swaps even if player one's keyboard keeps bit 0 set.
        const auto changes=input->take_changes()|(previous^mask);
        memory.store<std::uint32_t>(gamepad_type+4,memory.load<std::uint32_t>(gamepad_type+4)|changes);
        for(auto& pad:input_handles) if(pad.id && !pad.removed) {
            pad.removed=(changes&(1U<<pad.port))!=0;
            if(!pad.removed) pad.last=input->state(pad.port);
        }
        memory.store<std::uint32_t>(gamepad_type,mask);
    }
    // Deluxe's pad reader 2BE50 cuts 5898 from every axis and stretches the rest
    // to -128..127. The GameCube games' stick code then applies its own dead zone
    // and curve. Return the axis that makes the reader produce what a GameCube
    // stick reports at the same tilt. See knowledge/stick_response.txt.
    std::int16_t gamecube_axis(unsigned port,unsigned axis,std::int16_t value) const {
        int range=axis<2?1008:917; // Tenths of a pad unit at full tilt.
        // An in-game calibration made without this option measured the reader's
        // full range. Keep that range, or full tilt would fall short of it.
        if(axis<2) for(unsigned notch:{0U,5U,8U,13U})
            if(std::abs(int(static_cast<std::int8_t>(memory.load<std::uint8_t>(0x00684078+port*16+notch))))>101) range=1270;
        const int pad=(std::abs(int(value))*range+163835)/327670;
        if(!pad) return 0;
        return static_cast<std::int16_t>(value<0?-(5898+(pad*26870+64)/128):5898+(pad*26869+63)/127);
    }
    void input_api(Cpu& cpu,std::uint32_t address) {
        constexpr std::uint32_t gamepad_type=0x0034148C,remote_type=0x003414F0;
        update_input();
        const auto type=[&](std::uint32_t value) {
            if(value!=gamepad_type && value!=remote_type) throw NativeBoundary(address,"unrecognized input device type");
            memory.access(value,12);return value;
        };
        const auto last_error=[&](std::uint32_t error) {
            const auto stack_base=memory.load<std::uint32_t>(cpu.fs_base+4);
            const auto index=memory.load<std::uint32_t>(image.tls->index_address);
            const auto tls=memory.load<std::uint32_t>(stack_base+index*4);
            memory.store<std::uint32_t>(tls+8,error);
        };
        if(address==0x003417A3) {
            const auto count=argument(cpu,0),array=argument(cpu,1);
            if(count>32) throw NativeBoundary(address,"input preallocation exceeds the native device bound");
            if(count) memory.access(array,count*8);
            for(unsigned i=0;i<count;++i) type(memory.load<std::uint32_t>(array+i*8));
            memory.store<std::uint32_t>(0x009544A0,0);
            finish(cpu,8);return;
        }
        if(address==0x00342371 || address==0x00342393) {
            const auto device=type(argument(cpu,0)),current_mask=memory.load<std::uint32_t>(device);
            if(address==0x00342371) {
                memory.store<std::uint32_t>(device+4,0);memory.store<std::uint32_t>(device+8,current_mask);
                finish(cpu,4,current_mask);
            } else {
                const auto additions=argument(cpu,1),removals=argument(cpu,2);
                memory.access(additions,4);memory.access(removals,4);
                const auto changed=memory.load<std::uint32_t>(device+4),previous=memory.load<std::uint32_t>(device+8);
                const auto reconnected=changed&previous&current_mask;
                const auto added=(~previous&current_mask)|reconnected,removed=(~current_mask&previous)|reconnected;
                memory.store<std::uint32_t>(additions,added);memory.store<std::uint32_t>(removals,removed);
                memory.store<std::uint32_t>(device+4,0);memory.store<std::uint32_t>(device+8,current_mask);
                finish(cpu,12,(added|removed)!=0);
            }
            return;
        }
        if(address==0x00342242) {
            const auto device=type(argument(cpu,0)),port=argument(cpu,1),slot=argument(cpu,2),parameters=argument(cpu,3);
            if(parameters) {
                memory.access(parameters,4);
                if((memory.load<std::uint8_t>(parameters)&0xFC) || memory.load<std::uint8_t>(parameters+3)) {
                    last_error(87);finish(cpu,16,0);return;
                }
                if(!(memory.load<std::uint8_t>(parameters)&1)) throw NativeBoundary(address,"manual input polling is not yet bound");
            }
            if(device!=gamepad_type || port>=4 || slot) {last_error(87);finish(cpu,16,0);return;}
            if(!(input->connected()&(1U<<port))) {last_error(1167);finish(cpu,16,0);return;}
            const auto available=std::ranges::find(input_handles,0U,&InputHandle::id);
            if(available==input_handles.end() || next_input_handle>=0xF2FFFFFF) {last_error(8);finish(cpu,16,0);return;}
            *available={++next_input_handle,port,input->state(port)};finish(cpu,16,available->id);return;
        }
        const auto handle=argument(cpu,0);
        const auto found=std::ranges::find(input_handles,handle,&InputHandle::id);
        const bool valid=handle && found!=input_handles.end();
        if(address==0x00342298) {
            if(!valid) throw NativeBoundary(address,"invalid native input handle");
            *found={};finish(cpu,4);return;
        }
        const auto output=argument(cpu,1);
        if(address==0x003422A4) {
            memory.access(output,22);
            if(!valid) {finish(cpu,8,1167);return;}
            // 3422C3..342305 still copies the cached report after removal.
            const auto& state=found->last;
            memory.store<std::uint32_t>(output,state.packet);memory.store<std::uint16_t>(output+4,state.buttons);
            for(unsigned i=0;i<8;++i) memory.store<std::uint8_t>(output+6+i,state.analog[i]);
            for(unsigned i=0;i<4;++i) memory.store<std::uint16_t>(output+14+i*2,static_cast<std::uint16_t>(
                host.gamecube_sticks?gamecube_axis(found->port,i,state.axes[i]):state.axes[i]));
            finish(cpu,8,found->removed?1167:0);return;
        }
        if(address==0x00342317) {
            memory.access(output,70);
            const auto event_handle=memory.load<std::uint32_t>(output+4);
            const auto event=handles.find(event_handle);
            const auto notify=event!=handles.end() && event->second.kind==Object::Kind::event?event->second.address:0;
            if(!notify) memory.store<std::uint32_t>(output+4,0); // 342D19
            memory.store<std::uint32_t>(output+12,notify);
            const auto status=valid && !found->removed?input->rumble(found->port,memory.load<std::uint16_t>(output+66),memory.load<std::uint16_t>(output+68)):1167U;
            memory.store<std::uint8_t>(output+64,0);memory.store<std::uint8_t>(output+65,6);
            // SDL accepted the effect. Publish completion on the following
            // device poll or scheduler pass, retaining the event until then.
            if(!status) {
                found->feedback=output;found->event=notify;++pending_feedback;
                if(notify) ++object_references[notify];
            } else if(notify) signal(notify);
            memory.store<std::uint32_t>(output,status?status:997U);
            finish(cpu,8,status?status:997U);return;
        }
        throw NativeBoundary(address,"native input API is unbound");
    }
    void graphics_helper(Cpu& cpu,std::uint32_t entry,std::uint32_t return_pc,std::span<const std::uint32_t> arguments={}) {
        if(!std::ranges::contains(native_graphics_helpers,entry))
            throw NativeBoundary(entry,"original graphics helper is not a declared native entry");
        const auto registers=cpu.registers;
        const auto flags=cpu.flags,pc=cpu.eip;
        const auto stack=registers[esp]-0x400-static_cast<std::uint32_t>(arguments.size()*4);
        memory.store<std::uint32_t>(stack,return_pc);
        for(unsigned i=0;i<arguments.size();++i) memory.store<std::uint32_t>(stack+4+i*4,arguments[i]);
        cpu.registers[esp]=stack;cpu.registers[ecx]=0x0032B6B0;
        invoke_native(cpu,memory,entry);
        if(cpu.eip!=return_pc || cpu.registers[esp]!=stack+4+arguments.size()*4)
            throw NativeBoundary(entry,"original graphics helper has an unexpected ABI");
        const auto result=cpu.registers[eax];
        cpu.registers=registers;cpu.registers[eax]=result;cpu.flags=flags;cpu.eip=pc;
    }
    void initialize_graphics(Cpu& cpu) {
        constexpr std::uint32_t context=0x0032B6B0;
        if(graphics || cpu.registers[ecx]!=context || memory.load<std::uint32_t>(0x0032B6A8)!=context)
            throw NativeBoundary(cpu.eip,"unsupported graphics device initialization context");
        const auto parameters=argument(cpu,0);
        memory.access(parameters,68);
        const auto width=memory.load<std::uint32_t>(parameters),height=memory.load<std::uint32_t>(parameters+4);
        const auto format=memory.load<std::uint32_t>(parameters+8),samples=memory.load<std::uint32_t>(parameters+16);
        const auto depth=memory.load<std::uint32_t>(parameters+36);
        if(!width || !height || width>4096 || height>4096 || (format!=0x12 && format!=0x1E) || (samples && samples!=0x11) ||
            (memory.load<std::uint32_t>(parameters+32) && depth!=0x2A && depth!=0x2E))
            throw NativeBoundary(cpu.eip,std::format("unsupported presentation {}x{} color {} samples {} depth {}",
                width,height,hex32(format),hex32(samples),hex32(depth)));
        graphics=host.renderer;
        if(graphics) graphics->resize(width,height);
        else {owned_graphics=std::make_unique<Renderer>(width,height);graphics=owned_graphics.get();}
        const auto raw=allocate(96,page,true,PAGE_READWRITE);
        if(!raw) {finish(cpu,4,0x8007000E);return;}
        const auto notification=raw|0x80000000U;
        // Preserve the original allocation layout and run the original pure SDK
        // setup helpers. Native D3D11 submission owns device work/completion.
        memory.store<std::uint32_t>(context+0x2488,notification);
        memory.store<std::uint32_t>(context+0x30,notification);
        memory.store<std::uint32_t>(context+0x2490,notification+32);
        memory.store<std::uint32_t>(context+0x248C,notification+64);
        graphics_helper(cpu,0x00320410,0x00323134);
        if(static_cast<std::int32_t>(cpu.registers[eax])<0) {finish(cpu,4,cpu.registers[eax]);return;}
        gpu_cursor=memory.load<std::uint32_t>(context+0x24);
        // Verified handle/class pairs from the original 3230E0 initializer.
        constexpr std::array<GraphicsObject,11> graphics_objects{{{0xD,0x97},{0xE,0x39},{0x10,0x9F},{0x11,0x62},{0x12,0x44},
            {0x13,0x57},{0x14,0x43},{0x15,0x12},{0x16,0x72},{0x18,0x19},{0x19,0x30}}};
        gpu=std::make_unique<Gpu>(*graphics,memory,notification,graphics_objects);
        gpu->flip=host.flip;
        set_interface_hooks({[](void* context,std::uint32_t data) {static_cast<Gpu*>(context)->interface_texture(data);},
            [](void* context,std::uint64_t quad,const InterfaceSampleBounds& bounds) {static_cast<Gpu*>(context)->interface_bounds(quad,bounds);},gpu.get()});
        gpu->movie_texture=[this](std::uint32_t address) {
            return movie_frame_texture([this](std::uint32_t at) {
                std::uint32_t value=0;
                if(const auto* bytes=memory.try_access(at,sizeof(value))) std::memcpy(&value,bytes,sizeof(value));
                return value;
            },address);
        };
        gpu->completion=[this](std::uint32_t routine,std::uint32_t context) {
            if(!current) throw NativeBoundary(routine,"graphics completion has no active guest thread");
            const auto irql_address=current->tib+0x24;
            const auto prior=memory.load<std::uint8_t>(irql_address);
            memory.store<std::uint8_t>(irql_address,2);
            try {
                PerfScope guest(host.performance,PerfPhase::guest);
                const std::array arguments{context};user_callback(current->cpu,routine,arguments,true);
            } catch(...) {memory.store<std::uint8_t>(irql_address,prior);throw;}
            memory.store<std::uint8_t>(irql_address,prior);
        };
        memory.store<std::uint32_t>(0x0032B208,memory.load<std::uint32_t>(0x0032B208)|0xFF7F7F);
        memory.store<std::uint32_t>(context+0x94C,0x40);
        graphics_helper(cpu,0x00322830,0x0032347B);
        const std::array presentation{parameters};
        graphics_helper(cpu,0x00322B40,0x0032348A,presentation);
        if(static_cast<std::int32_t>(cpu.registers[eax])<0) {finish(cpu,4,cpu.registers[eax]);return;}
        memory.store<std::uint32_t>(context+0x794,0x0032DD28);
        const std::array shader4{4U},shader2{2U};
        graphics_helper(cpu,0x0031D5C0,0x003234EA,shader4);
        graphics_helper(cpu,0x0031D5C0,0x003234F1,shader2);
        memory.fill_elements<std::uint32_t>(0x0032DC10,0,0x46,false);
        memory.store<std::uint32_t>(0x0032DC14,0x10);
        const std::array targets{memory.load<std::uint32_t>(context+0x1A14),memory.load<std::uint32_t>(context+0x1A20)};
        graphics_helper(cpu,0x0031DC00,0x0032351C,targets);
        graphics_helper(cpu,0x00322940,0x00323521);
        const std::array clear{0U,0U,3U,0U,0x3F800000U,0U};
        graphics_helper(cpu,0x0031AF10,0x00323535,clear);
        const std::array flicker{5U},luma{0U};
        graphics_helper(cpu,0x0031D990,0x00323590,flicker);
        graphics_helper(cpu,0x0031D9E0,0x00323597,luma);
        dispatcher(context+0x1DBC,1,16,0);
        host.vblank_callback_slot=context+0x1DB8;
        graphics_initialized=true;video_started=std::chrono::steady_clock::now();
        finish(cpu,4,success);
    }
    void submit_graphics() {
        constexpr std::uint32_t context=0x0032B6B0;
        if(!gpu) throw std::runtime_error("Graphics submission precedes native device creation");
        const auto flags=memory.load<std::uint32_t>(context+8);
        const auto end=memory.load<std::uint32_t>(context+((flags&4)?0x770:0));
        const auto begin=memory.load<std::uint32_t>(context+0x24),limit=memory.load<std::uint32_t>(context+0x28);
        if(gpu_cursor<begin || end<gpu_cursor || end>limit) throw std::runtime_error("Graphics submission left its SDK push-buffer ring");
        if(end!=gpu_cursor) {
            gpu->submit(gpu_cursor,end,current && gpu->capture_status().pending?memory.load<std::uint32_t>(current->cpu.registers[esp]):0);gpu_cursor=end;
        }
    }
    void graphics_api(Cpu& cpu,std::string_view api) {
        constexpr std::uint32_t context=0x0032B6B0;
        if(api=="D3D_Initialize") {initialize_graphics(cpu);return;}
        if(!gpu) throw NativeBoundary(cpu.eip,"graphics API precedes native device creation");
        if(api=="D3D_LockTexture" || api=="D3D_LockSurface") {
            const bool texture=api=="D3D_LockTexture";
            const auto resource=argument(cpu,0),level=texture?argument(cpu,1):0U;
            const auto output=argument(cpu,texture?2:1),rectangle=argument(cpu,texture?3:2),flags=argument(cpu,texture?4:3);
            auto& event=texture_history[texture_locks++%texture_history.size()];event={};
            event.tick=simulation_steps;event.callsite=diagnostic_word(cpu.registers[esp]);event.texture=texture;
            event.resource=resource;event.level=level;event.output=output;event.rectangle=rectangle;event.flags=flags;
            const auto header=diagnostic_bytes(resource,sizeof(event.header));event.header_readable=header.size()==sizeof(event.header);
            if(event.header_readable) std::memcpy(event.header.data(),header.data(),header.size());
            const std::array arguments{resource,0U,level,output,rectangle,flags};
            // Keep the original SDK's format, mip, rectangle and address rules.
            graphics_helper(cpu,0x00321BA0,0x0031F580,arguments);
            event.pitch=diagnostic_word(output);event.pointer=diagnostic_word(output+4);event.completed=true;
            if(!(flags&0x80)) { // Xbox D3DLOCK_READONLY; 0x10 is NOFLUSH.
                const auto pointer=memory.load<std::uint32_t>(output+4)&0x0FFFFFFFU;
                const auto block=allocation(pointer);
                if(block==allocations.end()) throw NativeBoundary(cpu.eip,std::format(
                    "texture write lock has no native allocation (resource {}, pixels {}, caller {})",hex32(resource),hex32(event.pointer),hex32(event.callsite)));
                gpu->invalidate_memory(block->first,block->second.size);
            }
            finish(cpu,texture?20:16);return;
        }
        if(api=="D3D_IsBusy") {finish(cpu,0,gpu->busy()?1:0);return;}
        if(api=="D3D_BlockOnTime") {
            auto issued=memory.load<std::uint32_t>(context+0x2C);
            const auto address=memory.load<std::uint32_t>(context+0x30),requested=argument(cpu,0);
            if(gpu->time_pending(address,issued,requested)) {
                // 3209B4..3209CB: a request for the next timestamp must
                // issue it first. Keep the SDK's ring and record lookup.
                if(requested==issued) {
                    constexpr std::array flags{0U};
                    graphics_helper(cpu,0x003208D0,0x003209BF,flags);
                    issued=memory.load<std::uint32_t>(context+0x2C);
                }
                cpu.registers[eax]=requested;
                graphics_helper(cpu,0x003204E0,0x003209C7);
                if(cpu.registers[eax]) {
                    submit_graphics();gpu->wait_time(address,issued,requested);
                }
            }
            finish(cpu,8);return;
        }
        if(api=="D3D_KickOff") {
            if(cpu.registers[ecx]!=context) throw NativeBoundary(cpu.eip,"unsupported SDK submission context");
            submit_graphics();finish(cpu,0);return;
        }
        if(api=="D3D_ReserveSpace") {
            const auto flags=memory.load<std::uint32_t>(context+8),cursor=memory.load<std::uint32_t>(context);
            if(flags&4) {
                const auto buffer=memory.load<std::uint32_t>(context+0x764),base=memory.load<std::uint32_t>(buffer+4);
                memory.store<std::uint32_t>(context+0x768,memory.load<std::uint32_t>(context+0x768)+cursor-base);
                memory.store<std::uint32_t>(context,base);finish(cpu,8,base);return;
            }
            const auto minimum=argument(cpu,0),maximum=argument(cpu,1);
            const auto begin=memory.load<std::uint32_t>(context+0x24),end=memory.load<std::uint32_t>(context+0x28);
            if(minimum>maximum || maximum>end-begin-0x204 || cursor<begin || cursor>end)
                throw NativeBoundary(cpu.eip,"invalid SDK push-buffer reservation");
            auto next=cursor;
            if(maximum+0x204>end-cursor) {
                submit_graphics();next=begin;gpu_cursor=begin;memory.store<std::uint32_t>(context,next);
                memory.store<std::uint32_t>(context+0x40,memory.load<std::uint32_t>(context+0x40)+1);
                memory.store<std::uint32_t>(context+0x44,cursor-begin);
            }
            memory.store<std::uint32_t>(context+4,std::min(end,next+maximum)-0x204);
            finish(cpu,8,next);return;
        }
        if(api=="D3D_SetTileNoWait") {
            const auto index=argument(cpu,0),tile=argument(cpu,1);
            if(index>=8) throw NativeBoundary(cpu.eip,"invalid SDK graphics tile index");
            const auto cache=context+0x1AC0+index*24;
            if(!tile || !memory.load<std::uint32_t>(tile+4)) memory.fill_elements<std::uint32_t>(cache,0,6,false);
            else {
                const auto pointer=memory.load<std::uint32_t>(tile+4),size=memory.load<std::uint32_t>(tile+8),pitch=memory.load<std::uint32_t>(tile+12);
                if(!size || !pitch || (pitch&63U) || allocation(pointer)==allocations.end())
                    throw NativeBoundary(cpu.eip,"tile requires allocated storage and aligned pitch");
                memory.access(pointer,size);
                if(graphics->stats().draws) throw NativeBoundary(cpu.eip,"changing a submitted tile requires resource migration");
                std::memmove(memory.access(cache,24),memory.access(tile,24),24);
                if(!(memory.load<std::uint32_t>(tile)&0x80000000U)) {
                    memory.store<std::uint32_t>(cache+16,0);memory.store<std::uint32_t>(cache+20,0);
                }
            }
            finish(cpu,8);return;
        }
        if(api=="D3D_BlockUntilVerticalBlank") {
            const auto due=video_started+std::chrono::nanoseconds(((video_ticks+1)*1000000000+59)/60);
            if(std::chrono::steady_clock::now()<due) yield(ThreadState::waiting,0,due);
            memory.store<std::uint32_t>(context+0x1DC0,0);finish(cpu,0);return;
        }
        throw NativeBoundary(cpu.eip,"native graphics API is not bound");
    }
    AudioFormat audio_format(std::uint32_t address) {
        if(!address) throw NativeBoundary(current->cpu.eip,"sound format pointer is null");
        AudioFormat result;
        result.tag=memory.load<std::uint16_t>(address);result.channels=memory.load<std::uint16_t>(address+2);
        result.rate=memory.load<std::uint32_t>(address+4);result.block_align=memory.load<std::uint16_t>(address+12);
        result.bits=memory.load<std::uint16_t>(address+14);
        if(result.tag==0x69) result.samples_per_block=memory.load<std::uint16_t>(address+18);
        return result;
    }
    void audio_mixbins(std::uint32_t identifier,std::uint32_t address,bool volumes_only=false) {
        if(!address) {
            if(volumes_only) throw std::runtime_error("Sound mix-bin volume pointer is null");
            constexpr std::array<MixBin,2> defaults{{{0,0},{1,0}}};audio->mixbins(identifier,defaults);return;
        }
        const auto count=memory.load<std::uint32_t>(address),pairs=memory.load<std::uint32_t>(address+4);
        if(count>(volumes_only?32U:8U)) throw std::runtime_error("Sound mix-bin list exceeds its capacity");
        std::array<MixBin,32> bins{};
        for(unsigned i=0;i<count;++i) bins[i]={memory.load<std::uint32_t>(pairs+i*8),std::bit_cast<std::int32_t>(memory.load<std::uint32_t>(pairs+i*8+4))};
        audio->mixbins(identifier,std::span(bins).first(count),volumes_only);
    }
    bool audio_data(AudioBuffer& buffer,std::uint32_t pointer,std::uint32_t size) {
        std::uint32_t owned=0;
        if(!pointer && size) {
            owned=allocate(size,page,true,PAGE_READWRITE);
            if(!owned) return false;
            pointer=owned;
        }
        const auto bytes=size?std::span(static_cast<const std::byte*>(memory.access(pointer,size)),size):std::span<const std::byte>{};
        audio->bind(buffer.identifier,bytes,pointer);
        if(buffer.owned_data) release_allocation(buffer.owned_data);
        buffer.data=pointer;buffer.size=size;buffer.owned_data=owned;
        // SMB Deluxe's settings layout differs from the other title's SDK:
        // sample pointer/size are +BC/+C0, then play and loop regions at +C4.
        memory.store<std::uint32_t>(buffer.descriptor+0xBC,pointer);memory.store<std::uint32_t>(buffer.descriptor+0xC0,size);
        memory.store<std::uint32_t>(buffer.descriptor+0xC4,0);memory.store<std::uint32_t>(buffer.descriptor+0xC8,size);
        memory.store<std::uint32_t>(buffer.descriptor+0xCC,0);memory.store<std::uint32_t>(buffer.descriptor+0xD0,size);
        return true;
    }
    void audio_api(Cpu& cpu,std::string_view api) {
        const auto address=cpu.eip;
        if(api=="DirectSoundCreate") {
            if(argument(cpu,0) || argument(cpu,2)) {finish(cpu,12,0x80070057);return;}
            if(!audio) {
                audio=std::make_unique<Audio>(true,host.mute_audio);
                audio->output_gain(host.mute_audio?0:output_gain);
                audio->recording(host.performance && host.performance->active());
            }
            if(!audio_device) {
                const auto raw=allocate(44,page,true,PAGE_READWRITE);
                if(!raw){finish(cpu,12,0x8007000E);return;}
                memory.store<std::uint32_t>(raw,0x00463640);memory.store<std::uint32_t>(raw+4,2);
                memory.store<std::uint32_t>(raw+16,raw+16);memory.store<std::uint32_t>(raw+20,raw+16);
                memory.store<std::uint32_t>(0x00341288,raw);audio_device=raw+8;
            }
            ++audio_references;memory.store<std::uint32_t>(argument(cpu,1),audio_device);finish(cpu,12,success);return;
        }
        if(!audio) throw NativeBoundary(address,"native sound device has not been created");
        if(const auto error=audio->failure();!error.empty()) throw NativeBoundary(address,error);
        if(api=="CDirectSound_DoWork") {
            for(const auto& [object,buffer]:audio_buffers)
                memory.store<std::uint16_t>(buffer.voice+18,static_cast<std::uint16_t>((audio->status(buffer.identifier)&1)?3:1));
            finish(cpu,4);return;
        }
        const auto object=argument(cpu,0);
        if(api=="IDirectSound_CreateSoundBuffer") {
            if(object!=audio_device || argument(cpu,3)) {finish(cpu,16,0x80070057);return;}
            const auto descriptor=argument(cpu,1),output=argument(cpu,2);
            if(memory.load<std::uint32_t>(descriptor)!=24) {finish(cpu,16,0x80070057);return;}
            const auto flags=memory.load<std::uint32_t>(descriptor+4),size=memory.load<std::uint32_t>(descriptor+8);
            if(flags&0x182000) throw NativeBoundary(address,"sound effect and submix buffers require their native routing implementation");
            const auto format=audio_format(memory.load<std::uint32_t>(descriptor+12));
            const auto identifier=audio->create(format);
            const auto raw=allocate(page,page,true,PAGE_READWRITE);
            if(!raw){audio->release(identifier);finish(cpu,16,0x8007000E);return;}
            const auto public_object=raw+28,body=raw+64,voice=raw+320;
            memory.store<std::uint32_t>(raw,0x00463670);memory.store<std::uint32_t>(raw+4,1);
            memory.store<std::uint32_t>(raw+8,audio_device-8);
            memory.store<std::uint32_t>(public_object,body);memory.store<std::uint32_t>(public_object+4,voice);
            memory.store<std::uint32_t>(body,0x00463680);memory.store<std::uint32_t>(body+4,1);
            memory.store<std::uint32_t>(body+8,flags);memory.store<std::uint16_t>(voice+18,1);
            AudioBuffer buffer{raw,body,voice,identifier};buffer.format=format;
            audio->headroom(identifier,(flags&0x10)?0:600);
            if(const auto bins=memory.load<std::uint32_t>(descriptor+16)) audio_mixbins(identifier,bins);
            if(size && !audio_data(buffer,0,size)) {
                audio->release(identifier);release_allocation(raw);finish(cpu,16,0x8007000E);return;
            }
            audio_buffers.emplace(public_object,buffer);
            memory.store<std::uint32_t>(output,public_object);finish(cpu,16,success);return;
        }
        const auto found=audio_buffers.find(object);
        if(found==audio_buffers.end()) throw NativeBoundary(address,"invalid native sound buffer");
        auto& buffer=found->second;
        const auto id=buffer.identifier;
        if(api=="IDirectSoundBuffer_Release") {
            const auto references=--buffer.references;
            if(!references){audio->release(id);if(buffer.owned_data)release_allocation(buffer.owned_data);release_allocation(buffer.raw);audio_buffers.erase(found);}
            finish(cpu,4,references);return;
        }
        if(api=="IDirectSoundBuffer_SetBufferData") {finish(cpu,12,audio_data(buffer,argument(cpu,1),argument(cpu,2))?success:0x8007000E);return;}
        if(api=="IDirectSoundBuffer_Play") {
            const auto flags=argument(cpu,3);
            if(argument(cpu,1) || argument(cpu,2) || (flags&~1U)) throw NativeBoundary(address,"unsupported sound play mode");
            audio->play(id,(flags&1)!=0);memory.store<std::uint16_t>(buffer.voice+18,3);finish(cpu,16,success);return;
        }
        if(api=="IDirectSoundBuffer_Stop") {audio->stop(id);memory.store<std::uint16_t>(buffer.voice+18,1);finish(cpu,4,success);return;}
        if(api=="IDirectSoundBuffer_GetStatus") {memory.store<std::uint32_t>(argument(cpu,1),audio->status(id));finish(cpu,8,success);return;}
        if(api=="IDirectSoundBuffer_GetCurrentPosition") {
            const auto position=audio->positions(id);
            if(argument(cpu,1)) memory.store<std::uint32_t>(argument(cpu,1),position.play);
            if(argument(cpu,2)) memory.store<std::uint32_t>(argument(cpu,2),position.write);
            finish(cpu,12,success);return;
        }
        if(api=="IDirectSoundBuffer_SetCurrentPosition") {audio->position(id,argument(cpu,1));finish(cpu,8,success);return;}
        if(api=="IDirectSoundBuffer_SetVolume") {audio->volume(id,std::bit_cast<std::int32_t>(argument(cpu,1)));finish(cpu,8,success);return;}
        if(api=="IDirectSoundBuffer_SetHeadroom") {audio->headroom(id,argument(cpu,1));finish(cpu,8,success);return;}
        if(api=="IDirectSoundBuffer_SetFrequency") {audio->frequency(id,argument(cpu,1));finish(cpu,8,success);return;}
        if(api=="IDirectSoundBuffer_SetMixBins" || api=="IDirectSoundBuffer_SetMixBinVolumes") {
            audio_mixbins(id,argument(cpu,1),api=="IDirectSoundBuffer_SetMixBinVolumes");finish(cpu,8,success);return;
        }
        if(api=="IDirectSoundBuffer_Lock") {
            auto offset=argument(cpu,1),size=argument(cpu,2);const auto flags=argument(cpu,7);
            if(flags&~3U) {finish(cpu,32,0x80070057);return;}
            if(flags&1) offset=audio->positions(id).write;
            if(flags&2) size=buffer.size;
            if(offset>buffer.size || size>buffer.size) {finish(cpu,32,0x80070057);return;}
            const auto first=std::min(size,buffer.size-offset);
            memory.store<std::uint32_t>(argument(cpu,3),buffer.data+offset);memory.store<std::uint32_t>(argument(cpu,4),first);
            if(argument(cpu,5) && argument(cpu,6)) {
                memory.store<std::uint32_t>(argument(cpu,5),first<size?buffer.data:0);memory.store<std::uint32_t>(argument(cpu,6),size-first);
            }
            finish(cpu,32,success);return;
        }
        throw NativeBoundary(address,"native sound operation is unbound");
    }
    void platform(Cpu& cpu,std::uint32_t address) {
        PerfScope scope(host.performance,PerfPhase::platform,address);
        const auto api=std::ranges::find(native_apis,address,&NativeApi::address);
        if(api!=native_apis.end() && api->name=="XMountUtilityDrive") {
            const auto title=std::format("{:08X}",image.title_id);
            const auto target="\\Device\\Harddisk0\\Partition3\\"+title;
            const auto path=writable_path(target);
            if(!path) throw NativeBoundary(address,"native utility drive has no valid storage path");
            const auto parent=user_root/"CACHE"/"PARTITION3";
            std::filesystem::create_directories(parent);
            if(argument(cpu,0) && std::filesystem::exists(*path)) {
                if(std::filesystem::weakly_canonical(path->parent_path())!=parent || path->filename()!=title)
                    throw NativeBoundary(address,"utility cache cleanup leaves its title directory");
                unsigned count=0;
                for(const auto& entry:std::filesystem::recursive_directory_iterator(*path))
                    if(++count>4096 || (GetFileAttributesW(entry.path().c_str())&FILE_ATTRIBUTE_REPARSE_POINT))
                        throw NativeBoundary(address,"utility cache cleanup is not bounded to ordinary title files");
                std::filesystem::remove_all(*path);
            }
            std::filesystem::create_directories(*path);
            volumes[3]={};
            const auto [link,inserted]=links.emplace("\\??\\Z:",target);
            if(!inserted && folded(link->second)!=folded(target)) throw NativeBoundary(address,"utility drive is mounted to another title");
            finish(cpu,4,1);return;
        }
        if(api!=std::end(native_apis)) {
            if(api->name.starts_with("DirectSound") || api->name.starts_with("IDirectSound") || api->name=="CDirectSound_DoWork") {audio_api(cpu,api->name);return;}
            if(api->name.starts_with("D3D_")) {graphics_api(cpu,api->name);return;}
            if(api->name.starts_with("XInput") || api->name=="XGetDevices" || api->name=="XGetDeviceChanges" || api->name=="XInitDevices") {
                input_api(cpu,address);return;
            }
        }
        if(!host.platform) throw NativeBoundary(address,"native platform function is not bound");
        host.platform(cpu,memory,address);
    }
    std::uint32_t open_writable(Cpu& cpu,const std::string& name,std::uint32_t access,std::uint32_t options,
                                std::uint32_t share,std::uint32_t disposition,std::uint32_t& information) {
        const auto path=writable_path(name);
        if(!path) return name_not_found;
        auto attributes=GetFileAttributesW(path->c_str());
        const bool existed=attributes!=INVALID_FILE_ATTRIBUTES;
        // Check the guest request before creating a directory or opening a
        // truncating native descriptor. POSIX O_RDONLY alone cannot guard either.
        if((options&0x1000) && !(access&DELETE)) return access_denied;
        if(existed && disposition==2) return 0xC0000035;
        if(existed && disposition==0 && !(access&DELETE)) return access_denied;
        if(existed && disposition>=4 && !(access&FILE_WRITE_DATA)) return access_denied;
        if((options&1) && !existed && (disposition==2 || disposition==3)) {
            if(!volume(name).available()) return 0xC000007F;
            if(!CreateDirectoryW(path->c_str(),nullptr)) return file_error(GetLastError());
            attributes=GetFileAttributesW(path->c_str());
            volume(name).update(*path,1);
        }
        const bool directory=attributes!=INVALID_FILE_ATTRIBUTES && (attributes&FILE_ATTRIBUTE_DIRECTORY)!=0;
        if((options&1) && !directory) return existed?0xC0000103:0xC000003A;
        if(directory && ((options&0x40) || disposition==0 || disposition>=4)) return 0xC00000BA;
        constexpr DWORD creation[]={CREATE_ALWAYS,OPEN_EXISTING,CREATE_NEW,OPEN_ALWAYS,TRUNCATE_EXISTING,CREATE_ALWAYS};
        const auto mode=directory?OPEN_EXISTING:creation[disposition];
        const auto flags=FILE_FLAG_BACKUP_SEMANTICS|((options&0x1000)?FILE_FLAG_DELETE_ON_CLOSE:0U)|
            ((options&0x30)?0U:FILE_FLAG_OVERLAPPED)|((options&2)?FILE_FLAG_WRITE_THROUGH:0U);
        const auto native=CreateFileW(path->c_str(),access,share,nullptr,mode,flags,nullptr);
        if(native==INVALID_HANDLE_VALUE) return file_error(GetLastError());
        auto file=std::make_shared<OpenFile>();file->native=native;file->host_path=*path;
        file->path=name;file->access=access;file->share=share;file->options=options;
        file->delete_on_close=(options&0x1000)!=0;
        file->entry.attributes=static_cast<std::uint8_t>(directory?0x10:0x20);
        if(!directory && (!existed || !disposition || disposition>=4)) update_allocation(*file);
        const auto base=allocate_object();
        if(!base) return no_memory;
        const auto address=base|0x80000000U,handle=next_handle;next_handle+=4;
        memory.store<std::uint16_t>(address,5);
        memory.store<std::uint8_t>(address+2,file_access_flags(access,share));
        dispatcher(address+0x28,1,16,1);dispatcher(address+0x38,0,16,1);
        const Object object{Object::Kind::file,address,nullptr,file};handles.emplace(handle,object);objects.emplace(address,object);
        memory.store<std::uint32_t>(argument(cpu,0),handle);
        information=!existed?2:disposition==0?0:disposition==4 || disposition==5?3:1;
        return success;
    }
    std::uint32_t convert_string(Cpu& cpu,bool to_unicode) {
        const auto destination=argument(cpu,0),source=argument(cpu,1);
        const auto length=memory.load<std::uint16_t>(source),maximum=memory.load<std::uint16_t>(source+2);
        const auto input_address=memory.load<std::uint32_t>(source+4);
        if(length>maximum || (to_unicode?false:(length&1)!=0)) return invalid_parameter;
        const auto bytes=length?memory.access(input_address,length):nullptr;
        int characters=0;
#ifdef _WIN32
        if(length) characters=to_unicode?MultiByteToWideChar(1252,0,static_cast<const char*>(bytes),length,nullptr,0):
            WideCharToMultiByte(1252,0,static_cast<const wchar_t*>(bytes),length/2,nullptr,0,nullptr,nullptr);
        if(length && !characters) return invalid_parameter;
#else
        characters=to_unicode?length:length/2;
#endif
        const auto unit=to_unicode?2U:1U,required=(static_cast<unsigned>(characters)+1)*unit;
        if(required>UINT16_MAX) return 0xC0000106;
        auto output=memory.load<std::uint32_t>(destination+4);
        if(argument(cpu,2)) {
            output=allocate(required,page,true,PAGE_READWRITE);
            if(!output) return no_memory;
            output|=0x80000000U;
            memory.store<std::uint16_t>(destination+2,static_cast<std::uint16_t>(required));
            memory.store<std::uint32_t>(destination+4,output);
        } else if(memory.load<std::uint16_t>(destination+2)<required) return 0x80000005;
        auto target=memory.access(output,required);
        if(characters) {
#ifdef _WIN32
            const auto written=to_unicode?MultiByteToWideChar(1252,0,static_cast<const char*>(bytes),length,static_cast<wchar_t*>(target),characters):
                WideCharToMultiByte(1252,0,static_cast<const wchar_t*>(bytes),length/2,static_cast<char*>(target),characters,nullptr,nullptr);
            if(written!=characters) return invalid_parameter;
#else
            constexpr std::array<char16_t,32> cp1252{0x20AC,0x81,0x201A,0x192,0x201E,0x2026,0x2020,0x2021,0x2C6,0x2030,0x160,0x2039,0x152,0x8D,0x17D,0x8F,
                0x90,0x2018,0x2019,0x201C,0x201D,0x2022,0x2013,0x2014,0x2DC,0x2122,0x161,0x203A,0x153,0x9D,0x17E,0x178};
            for(unsigned i=0;i<unsigned(characters);++i) {
                if(to_unicode) {
                    const auto value=static_cast<const unsigned char*>(bytes)[i];
                    const auto converted=char16_t(value>=0x80 && value<0xA0?cp1252[value-0x80]:value);
                    std::memcpy(static_cast<std::byte*>(target)+i*2,&converted,2);
                } else {
                    char16_t value;std::memcpy(&value,static_cast<const std::byte*>(bytes)+i*2,2);
                    const auto found=std::ranges::find(cp1252,value);
                    // Report unsupported best-fit mappings instead of accepting
                    // a different filename or overwriting another save.
                    if(value>255 && found==cp1252.end()) return invalid_parameter;
                    static_cast<unsigned char*>(target)[i]=found!=cp1252.end()?static_cast<unsigned char>(0x80+std::distance(cp1252.begin(),found)):static_cast<unsigned char>(value);
                }
            }
#endif
        }
        std::memset(static_cast<std::byte*>(target)+required-unit,0,unit);
        memory.store<std::uint16_t>(destination,static_cast<std::uint16_t>(required-unit));
        return success;
    }
    void io_status(std::uint32_t address,std::uint32_t status,std::uint32_t information=0) {
        memory.store<std::uint32_t>(address,status); memory.store<std::uint32_t>(address+4,information);
    }
    void trace_io(Cpu& cpu,unsigned ordinal,std::uint32_t status,std::uint32_t information,const std::string& path,
                  std::uint32_t options=0,std::uint32_t requested=0,std::uint64_t offset=0,std::uint32_t buffer=0) {
        if(host.trace_storage && folded(path).starts_with("\\DEVICE\\HARDDISK"))
            diagnostic_record(std::format("{{\"type\":\"storage_io\",\"ordinal\":{},\"path\":{},\"status\":{},\"bytes\":{},\"requested\":{},\"options_or_class\":{},\"offset\":{},\"callsite\":{}}}",
                ordinal,json(path),json(hex32(status)),information,requested,options,offset,json(hex32(memory.load<std::uint32_t>(cpu.registers[esp])))));
        if(live && !host.trace_io) return;
        if(io_trace.size()==64) io_trace.pop_front();
        io_trace.push_back({ordinal,status,information,memory.load<std::uint32_t>(cpu.registers[esp]),path,options,requested,offset,buffer});
    }
    bool valid_io(Cpu& cpu) {
        const auto event=argument(cpu,1);
        if(!event) return true;
        const auto found=handles.find(event);
        return found!=handles.end() && found->second.kind==Object::Kind::event;
    }
    void io_complete(Cpu& cpu,std::uint32_t status,std::uint32_t information=0) {
        const auto event=argument(cpu,1);
        io_status(argument(cpu,4),status,information);
        if(event) signal(handles.at(event).address);
        if((status>>30)!=3) queue_apc(*current,argument(cpu,2),argument(cpu,3),argument(cpu,4));
    }
    bool valid_file_transfer(const OpenFile& file,std::uint64_t offset,std::uint32_t length=0) const {
        const auto sector=file.native!=INVALID_HANDLE_VALUE?512U:2048U;
        // The native handles are buffered because original callers use ordinary
        // heap pointers. Guest unbuffered offsets and lengths still use sectors.
        return offset<=INT64_MAX && (!(file.options&8) || (!(offset%sector) && !(length%sector)));
    }
    std::uint32_t queue_io(Cpu& cpu,const Object& object,bool write,std::uint64_t offset) {
        auto& file=*object.file;
        const auto output=argument(cpu,5),length=argument(cpu,6),status=argument(cpu,4),event=argument(cpu,1);
        const auto fail=[&](std::uint32_t result) {
            signal(object.address+0x38);
            io_complete(cpu,result);trace_io(cpu,write?236:219,result,0,file.path,file.options,length,offset,output);return result;
        };
        memory.access(status,8);const auto buffer=memory.access(output,length);
        const auto size=file_size(file);
        if(!length) return fail(success);
        if(!write && offset>=size) return fail(end_of_file);
        const auto count=write?length:static_cast<std::uint32_t>(std::min<std::uint64_t>(length,size-offset));
        const auto disc_offset=offset+(file.device?0:std::uint64_t(file.entry.sector)*2048);
        if(!write && file.native==INVALID_HANDLE_VALUE &&
            read_cache.read(disc_offset,std::span(static_cast<std::byte*>(buffer),count))) {
            correct_read(file,offset,std::span(static_cast<std::byte*>(buffer),count));
            io_complete(cpu,success,count);
            signal(object.address+0x38);
            trace_io(cpu,219,success,count,file.path,file.options,length,offset,output);
            return success;
        }
        auto request=std::ranges::find(pending_io,false,&PendingIo::active);
        if(request==pending_io.end()) throw NativeBoundary(cpu.eip,"native asynchronous file queue exceeds 32 requests");
#ifdef _WIN32
        if(!request->overlap.hEvent) {
            request->overlap.hEvent=CreateEventW(nullptr,TRUE,FALSE,nullptr);
            if(!request->overlap.hEvent) return fail(no_memory);
        }
        const auto native_event=request->overlap.hEvent;
        request->overlap={};request->overlap.hEvent=native_event;ResetEvent(native_event);
#else
        request->overlap={};
#endif
        request->file=object.file;request->file_object=object.address;
        request->event=event?handles.at(event).address:0;request->status=status;
        request->issuer=current;request->apc_routine=argument(cpu,2);request->apc_context=argument(cpu,3);
        request->ordinal=write?236:219;request->callsite=memory.load<std::uint32_t>(cpu.registers[esp]);
        request->offset=offset;request->requested=length;request->buffer=output;
        request->native=file.native!=INVALID_HANDLE_VALUE?file.native:disc_io->native;
        const auto native_offset=offset+(file.native!=INVALID_HANDLE_VALUE || file.device?0:std::uint64_t(file.entry.sector)*2048);
        request->overlap.Offset=static_cast<DWORD>(native_offset);request->overlap.OffsetHigh=static_cast<DWORD>(native_offset>>32);
        io_status(status,0x103);memory.store<std::uint32_t>(object.address+0x38+4,0);
        if(request->event) memory.store<std::uint32_t>(request->event+4,0);
        const auto issued=write?WriteFile(request->native,buffer,count,nullptr,&request->overlap):
            ReadFile(request->native,buffer,count,nullptr,&request->overlap);
        if(!issued && GetLastError()!=ERROR_IO_PENDING) {
            const auto result=file_error(GetLastError());request->file.reset();return fail(result);
        }
        // Native handles alone do not retain the guest objects that completion
        // signals. Keep both alive even if another thread closes their handles.
        ++object_references[request->file_object];
        if(request->event) ++object_references[request->event];
        request->active=true;++pending_io_count;
        trace_io(cpu,request->ordinal,0x103,0,file.path,file.options,length,offset,output);
        return 0x103;
    }
    // Optional subtitle corrections replace only complete, verified original scripts.
    void correct_read(const OpenFile& file,std::uint64_t offset,std::span<std::byte> data) {
        if(host.corrected_subtitles && !file.device && file.native==INVALID_HANDLE_VALUE) correct_subtitles(file.path,offset,data);
    }
    void dispatch_io() {
        if(!pending_io_count) return;
        for(auto& request:pending_io) if(request.active) {
            DWORD transferred=0;
            const auto completed=GetOverlappedResult(request.native,&request.overlap,&transferred,FALSE);
            const auto error=completed?ERROR_SUCCESS:GetLastError();
            if(error==ERROR_IO_INCOMPLETE) continue;
            const auto result=completed?success:file_error(error);
            if(completed && request.ordinal==219 && request.file->native==INVALID_HANDLE_VALUE) {
                const auto offset=request.offset+(request.file->device?0:std::uint64_t(request.file->entry.sector)*2048);
                read_cache.insert(offset,Bytes(static_cast<const std::byte*>(memory.access(request.buffer,transferred)),transferred));
                // The cache keeps original bytes; corrections apply to each delivery.
                correct_read(*request.file,request.offset,std::span(static_cast<std::byte*>(memory.access(request.buffer,transferred)),transferred));
            }
            if(request.ordinal==236) update_allocation(*request.file);
            io_status(request.status,result,transferred);
            signal(request.file_object+0x38);
            if(request.event) signal(request.event);
            queue_apc(*request.issuer,request.apc_routine,request.apc_context,request.status);
            if(!live || host.trace_io) {
                if(io_trace.size()==64) io_trace.pop_front();
                io_trace.push_back({request.ordinal,result,transferred,request.callsite,request.file->path,
                    request.file->options,request.requested,request.offset,request.buffer});
            }
            const auto file_object=request.file_object,event=request.event;
            if(request.issuer->state==ThreadState::ended) reap_threads=true;
            request.file.reset();request.active=false;--pending_io_count;
            for(auto address:{file_object,event}) if(address) {
                --object_references.at(address);release_object(address);
            }
        }
    }
    std::uint32_t open_file(Cpu& cpu,unsigned options_index,unsigned share_index,std::uint32_t disposition,std::uint32_t& information) {
        const auto name=object_name(argument(cpu,2));
        if(!name) return invalid_parameter;
        const auto access=file_access(argument(cpu,1)),options=argument(cpu,options_index),share=argument(cpu,share_index);
        if(disposition>5 || share>7 || (options&0x30)==0x30 || ((options&0x30) && !(access&SYNCHRONIZE)) ||
           ((options&1) && ((options&0x40) || disposition==0 || disposition>=4))) return invalid_parameter;
        const auto relative=disc_path(*name);
        if(!relative) return open_writable(cpu,*name,access,options,share,disposition,information);
        if(!disc) return no_media;
        const auto entry=disc->lookup(*relative);
        if(!entry) return name_not_found;
        if(disposition==2) return 0xC0000035; // FILE_CREATE on an existing path.
        if(disposition!=1 && disposition!=3) return write_protected;
        if(access&(DELETE|FILE_WRITE_DATA|FILE_APPEND_DATA|FILE_WRITE_EA|FILE_WRITE_ATTRIBUTES)) return access_denied;
        if((options&1) && !entry->directory()) return 0xC0000103;
        if((options&0x40) && entry->directory()) return 0xC00000BA;
        if(options&0x1000) return write_protected; // Delete on close.
        auto share_path="\\DEVICE\\CDROM0\\"+folded(*relative);
        for(const auto& [handle,existing]:handles) if(existing.kind==Object::Kind::file && existing.file->share_path==share_path) {
            if((access&file_share_read_rights) && (existing.file->access&file_share_read_rights) &&
                (!(existing.file->share&1) || !(share&1))) return 0xC0000043;
        }
        const auto base=allocate_object();
        if(!base) return no_memory;
        const auto address=base|0x80000000U,handle=next_handle; next_handle+=4;
        auto file=std::make_shared<OpenFile>();file->entry=*entry;file->path=*name;
        file->share_path=std::move(share_path);
        file->access=access;file->share=share;file->options=options;file->device=relative->empty();
        memory.store<std::uint16_t>(address,5);
        memory.store<std::uint8_t>(address+2,file_access_flags(access,share));
        // Xbox FILE_OBJECT uses four-byte packing: byte offset at +0x14,
        // lock event at +0x28 and completion event at +0x38.
        dispatcher(address+0x28,1,16,1);dispatcher(address+0x38,0,16,1);
        const Object object{Object::Kind::file,address,nullptr,file};
        handles.emplace(handle,object);objects.emplace(address,object);
        memory.store<std::uint32_t>(argument(cpu,0),handle);
        information=1;
        return success;
    }
    std::uint64_t file_size(const OpenFile& file) const {
        if(file.native!=INVALID_HANDLE_VALUE && !file.entry.directory()) {
            LARGE_INTEGER size;if(!GetFileSizeEx(file.native,&size)) throw std::runtime_error("Cannot query native file size");
            return static_cast<std::uint64_t>(size.QuadPart);
        }
        return file.device?disc->size():file.entry.directory()?0:file.entry.size;
    }
    void store_file_times(std::uint32_t output,const BY_HANDLE_FILE_INFORMATION& native) {
        // FATX has one update timestamp, exposed as both the last write and change time.
        const FILETIME times[]={native.ftCreationTime,native.ftLastAccessTime,native.ftLastWriteTime,native.ftLastWriteTime};
        for(unsigned i=0;i<4;++i) memory.store<std::uint64_t>(output+i*8,(std::uint64_t(times[i].dwHighDateTime)<<32)|times[i].dwLowDateTime);
    }
    std::uint32_t file_information(OpenFile& file,std::uint32_t output,std::uint32_t length,unsigned type,std::uint32_t& written) {
        unsigned required;
        switch(type) {
        case 4:required=36;break;case 5:required=24;break;case 6:required=8;break;case 7:case 8:case 16:case 17:required=4;break;
        case 9:required=4+static_cast<unsigned>(file.path.size());break;case 14:case 19:case 20:required=8;break;case 34:required=52;break;
        default:throw NativeBoundary(current->cpu.eip,std::format("unsupported file information class {}",type));
        }
        if(length<required) return buffer_too_small;
        auto data=static_cast<std::byte*>(memory.access(output,required));std::memset(data,0,required);
        std::uint64_t size=0,allocated=0;DWORD links=1;bool deleting=false,directory=file.entry.directory();
        if(type==5 || type==19 || type==20 || type==34) {
            if(file.native!=INVALID_HANDLE_VALUE) {
                FILE_STANDARD_INFO native{};
                if(!GetFileInformationByHandleEx(file.native,FileStandardInfo,&native,sizeof(native))) return file_error(GetLastError());
                size=native.EndOfFile.QuadPart;allocated=(std::max(size,std::uint64_t(native.AllocationSize.QuadPart))+16383)&~16383ULL;
                links=native.NumberOfLinks;deleting=native.DeletePending;directory=native.Directory;
            } else {size=file_size(file);allocated=(size+2047)&~2047ULL;}
        }
        auto attributes=static_cast<std::uint32_t>(file.entry.attributes)|(file.native==INVALID_HANDLE_VALUE?1U:0U);
        if(file.native!=INVALID_HANDLE_VALUE && (type==4 || type==34)) {
            BY_HANDLE_FILE_INFORMATION native{};
            if(!GetFileInformationByHandle(file.native,&native)) return file_error(GetLastError());
            attributes=native.dwFileAttributes;
            store_file_times(output,native);
        }
        switch(type) {
        case 4:memory.store<std::uint32_t>(output+32,attributes);break;
        case 5:memory.store<std::uint64_t>(output,allocated);memory.store<std::uint64_t>(output+8,size);
            memory.store<std::uint32_t>(output+16,links);memory.store<std::uint8_t>(output+20,deleting);
            memory.store<std::uint8_t>(output+21,directory);break;
        case 6:
            if(file.native!=INVALID_HANDLE_VALUE) {
                BY_HANDLE_FILE_INFORMATION native{};
                if(!GetFileInformationByHandle(file.native,&native)) return file_error(GetLastError());
                memory.store<std::uint64_t>(output,(static_cast<std::uint64_t>(native.nFileIndexHigh)<<32)|native.nFileIndexLow);
            } else memory.store<std::uint64_t>(output,file.entry.sector);
            break;
        case 8:memory.store<std::uint32_t>(output,file.access);break;
        case 9:memory.store<std::uint32_t>(output,static_cast<std::uint32_t>(file.path.size()));
            std::memcpy(data+4,file.path.data(),file.path.size());break;
        case 14:memory.store<std::uint64_t>(output,file.position);break;
        case 16:memory.store<std::uint32_t>(output,file.options);break;
        case 17:memory.store<std::uint32_t>(output,file.native!=INVALID_HANDLE_VALUE?511:2047);break;
        case 19:memory.store<std::uint64_t>(output,allocated);break;
        case 20:memory.store<std::uint64_t>(output,size);break;
        case 34:memory.store<std::uint64_t>(output+32,allocated);memory.store<std::uint64_t>(output+40,size);
            memory.store<std::uint32_t>(output+48,attributes);break;
        }
        written=required;return success;
    }
    std::uint32_t disc_control(Cpu& cpu,OpenFile& file,std::uint32_t& written) {
        if(!file.device) return invalid_parameter;
        const auto code=argument(cpu,5),request=argument(cpu,6),input_length=argument(cpu,7),output=argument(cpu,8),output_length=argument(cpu,9);
        if(code==0x4D014) {
            if(input_length<44 || memory.load<std::uint16_t>(request)!=44) return invalid_parameter;
            memory.access(request,44);
            const auto opcode=memory.load<std::uint8_t>(request+28);
            const auto mode=memory.load<std::uint8_t>(request+30)&0x3FU;
            // READ DVD STRUCTURE requests physical optical/security data absent
            // from a partition-only XISO. Return the real unsupported status;
            // the original caller decides whether it can continue.
            if(opcode==0xAD) return 0xC00000BB;
            if(opcode!=0x5A || mode!=0x3E) throw NativeBoundary(cpu.eip,std::format("unsupported virtual disc SCSI command 0x{:02X}, page 0x{:02X}",opcode,mode));
            if(memory.load<std::uint8_t>(request+8)!=1) return invalid_parameter;
            const auto capacity=memory.load<std::uint32_t>(request+12),buffer=memory.load<std::uint32_t>(request+20);
            const auto requested=(memory.load<std::uint8_t>(request+35)<<8)|memory.load<std::uint8_t>(request+36);
            const auto count=std::min({capacity,static_cast<unsigned>(requested),28U});
            // A mounted partition-only XISO is an already readable virtual Xbox
            // data partition. This reports that provider's state, not a physical
            // drive's authentication transcript or fabricated security sector.
            std::array<std::byte,28> mode_page{};
            mode_page[1]=std::byte{26};mode_page[8]=std::byte{0x3E};mode_page[9]=std::byte{18};
            mode_page[10]=mode_page[11]=mode_page[12]=std::byte{1};mode_page[13]=std::byte{0xD0};
            if(count) std::memcpy(memory.access(buffer,count),mode_page.data(),count);
            memory.store<std::uint8_t>(request+2,0);memory.store<std::uint32_t>(request+12,count);
            if(output_length) {if(output_length<44) return buffer_too_small;std::memmove(memory.access(output,44),memory.access(request,44),44);}
            written=44;return success;
        }
        throw NativeBoundary(cpu.eip,std::format("unsupported virtual disc IOCTL 0x{:08X}",code));
    }
    template<unsigned Ordinal> void service(Cpu& cpu) {
        PerfScope scope(host.performance,PerfPhase::kernel,Ordinal);
        ++service_calls[Ordinal]; clock_data();
        if constexpr(Ordinal==327 || Ordinal==328) {
            const auto pointer=argument(cpu,0);
            const auto section=std::ranges::find(image.sections,pointer,&Section::header_address);
            if(section==image.sections.end()) {finish(cpu,4,invalid_parameter);return;}
            const auto count=memory.load<std::uint32_t>(pointer+24);
            if constexpr(Ordinal==327) {
                if(count==UINT32_MAX) {finish(cpu,4,invalid_parameter);return;}
                if(!count) {
                    image.load_section(*section,std::span(static_cast<std::byte*>(memory.access(section->address,section->size)),section->size));
                    for(const auto reference:{section->head_reference,section->tail_reference}) if(reference)
                        memory.store<std::uint16_t>(reference,memory.load<std::uint16_t>(reference)+1);
                }
                memory.store<std::uint32_t>(pointer+24,count+1);
            } else {
                if(!count) {finish(cpu,4,invalid_parameter);return;}
                memory.store<std::uint32_t>(pointer+24,count-1);
                if(count==1) {
                    std::memset(memory.access(section->address,section->size),0,section->size);
                    for(const auto reference:{section->head_reference,section->tail_reference}) if(reference)
                        memory.store<std::uint16_t>(reference,memory.load<std::uint16_t>(reference)-1);
                }
            }
            finish(cpu,4,success);
        } else if constexpr(Ordinal==190 || Ordinal==202) {
            std::uint32_t information=0;
            const auto result=open_file(cpu,Ordinal==190?8:5,Ordinal==190?6:4,Ordinal==190?argument(cpu,7):1U,information);
            trace_io(cpu,Ordinal,result,information,object_name(argument(cpu,2)).value_or("<invalid object attributes>"));
            io_status(argument(cpu,3),result,information);finish(cpu,Ordinal==190?36:24,result);
        } else if constexpr(Ordinal==219 || Ordinal==236 || Ordinal==196 || Ordinal==207) {
            constexpr unsigned cleanup=Ordinal==219 || Ordinal==236?32:40;
            if(!valid_io(cpu)) {io_status(argument(cpu,4),invalid_handle);finish(cpu,cleanup,invalid_handle);return;}
            const auto found=handles.find(argument(cpu,0));
            if(found==handles.end() || found->second.kind!=Object::Kind::file) {io_complete(cpu,invalid_handle);finish(cpu,cleanup,invalid_handle);return;}
            auto& file=*found->second.file;
            std::uint32_t result=success,written=0,trace_buffer=0,trace_requested=0;
            std::uint64_t trace_offset=0;
            if constexpr(Ordinal==219 || Ordinal==236) {
                const auto output=argument(cpu,5),length=argument(cpu,6),offset_pointer=argument(cpu,7);
                auto offset=offset_pointer?memory.load<std::uint64_t>(offset_pointer):UINT64_MAX-1;
                if(offset==UINT64_MAX-1) offset=file.position;
                constexpr auto transfer_rights=Ordinal==219?FILE_READ_DATA:(FILE_WRITE_DATA|FILE_APPEND_DATA);
                const bool append_only=Ordinal==236 && (file.access&FILE_APPEND_DATA) && !(file.access&FILE_WRITE_DATA);
                if(Ordinal==236 && (append_only || offset==UINT64_MAX) && (file.access&transfer_rights)) offset=file_size(file);
                trace_buffer=output;trace_requested=length;trace_offset=offset;
                if(file.entry.directory() && !file.device) result=0xC00000BA;
                else if(Ordinal==236 && file.native==INVALID_HANDLE_VALUE) result=write_protected;
                else if(!(file.access&transfer_rights)) result=access_denied;
                else if(!valid_file_transfer(file,offset,length)) result=invalid_parameter;
                else if(Ordinal==236 && length && !volume(file.path).fits(file.host_path,offset+length)) result=0xC000007F;
                else if(!(file.options&0x30)) {
                    finish(cpu,cleanup,queue_io(cpu,found->second,Ordinal==236,offset));return;
                } else if(file.native!=INVALID_HANDLE_VALUE) {
                    const LARGE_INTEGER position{.QuadPart=static_cast<LONGLONG>(offset)};
                    if(!append_only && !SetFilePointerEx(file.native,position,nullptr,FILE_BEGIN)) result=file_error(GetLastError());
                    else {
                        const auto buffer=memory.access(output,length);
                        BOOL completed;DWORD native_written=0;
                        if constexpr(Ordinal==219) completed=ReadFile(file.native,buffer,length,&native_written,nullptr);
                        else completed=WriteFile(file.native,buffer,length,&native_written,nullptr);
                        if constexpr(Ordinal==236) if(completed) update_allocation(file);
                        written=native_written;
                        if(!completed) result=file_error(GetLastError());
                        else if constexpr(Ordinal==219) {if(!written && length) result=end_of_file;}
                    }
                } else if(length) {
                    const auto size=file_size(file);
                    if(offset>=size) result=end_of_file;
                    else {
                        written=static_cast<std::uint32_t>(std::min<std::uint64_t>(length,size-offset));
                        const std::span destination(static_cast<std::byte*>(memory.access(output,written)),written);
                        if(file.device) disc->read(offset,destination);
                        else {disc->read(file.entry,offset,destination);correct_read(file,offset,destination);}
                    }
                }
                if(!(file.options&0x30)) signal(found->second.address+0x38);
                else if(result==success && written) {
                    file.position=offset+written;memory.store<std::uint64_t>(found->second.address+0x14,file.position);
                }
            } else if constexpr(Ordinal==196) result=disc_control(cpu,file,written);
            else {
                const auto output=argument(cpu,5),length=argument(cpu,6),type=argument(cpu,7),pattern=argument(cpu,8);
                if(!file.entry.directory()) result=0xC0000103;
                else if(!(file.access&FILE_READ_DATA)) result=access_denied; // FILE_LIST_DIRECTORY
                else if(type!=1 && type!=12) throw NativeBoundary(cpu.eip,std::format("unsupported directory information class {}",type));
                else {
                    if(argument(cpu,9) || !file.listing_loaded) {
                        if(!file.listing_loaded) file.pattern=pattern?counted_string(pattern):"*";
                        if(file.native!=INVALID_HANDLE_VALUE) {
                            file.listing.clear();
                            for(const auto& entry:std::filesystem::directory_iterator(file.host_path)) {
                                if(file.listing.size()>=max_directory_entries || entry.is_symlink()) throw NativeBoundary(cpu.eip,"native directory exceeds its bound or contains a link");
                                const auto size=entry.is_directory()?0:entry.file_size();
                                if(size>UINT32_MAX) throw NativeBoundary(cpu.eip,"native directory contains a file larger than Xbox supports");
                                const auto attributes=GetFileAttributesW(entry.path().c_str());
                                if(attributes==INVALID_FILE_ATTRIBUTES) throw NativeBoundary(cpu.eip,"cannot query native directory entry attributes");
                                file.listing.push_back({utf8(entry.path().filename().native()),0,static_cast<std::uint32_t>(size),static_cast<std::uint8_t>(attributes)});
                            }
                            std::ranges::sort(file.listing,[](const auto& a,const auto& b) {return folded(a.name)<folded(b.name);});
                        } else {
                            const auto relative=disc_path(file.path);
                            if(!relative) throw NativeBoundary(cpu.eip,"directory left its mounted disc");
                            file.listing=disc->list(*relative);
                        }
                        file.listing_position=0;file.listing_loaded=true;
                    }
                    bool any=false;
                    while(file.listing_position<file.listing.size()) {
                        const auto& entry=file.listing[file.listing_position];
                        if(!wildcard(file.pattern,entry.name)) {++file.listing_position;continue;}
                        const auto header=type==1?64U:12U;
                        const auto name_length=static_cast<unsigned>(entry.name.size()),required=align_up(header+name_length,8);
                        if(required>length-written) {if(!any) result=0x80000005;break;}
                        const auto destination=output+written;
                        std::memset(memory.access(destination,required),0,required);
                        memory.store<std::uint32_t>(destination+4,static_cast<std::uint32_t>(file.listing_position));
                        if(type==1) {
                            if(file.native!=INVALID_HANDLE_VALUE) {
                                OpenFile item;item.native=CreateFileW((file.host_path/entry.name).c_str(),FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
                                BY_HANDLE_FILE_INFORMATION native{};
                                // The listing is a snapshot; a file deleted since then keeps empty times.
                                if(item.native!=INVALID_HANDLE_VALUE && GetFileInformationByHandle(item.native,&native)) store_file_times(destination+8,native);
                            }
                            memory.store<std::uint64_t>(destination+40,entry.directory()?0:entry.size);
                            const auto unit=file.native!=INVALID_HANDLE_VALUE?16384ULL:2048ULL;
                            memory.store<std::uint64_t>(destination+48,entry.directory()?0:(static_cast<std::uint64_t>(entry.size)+unit-1)&~(unit-1));
                            memory.store<std::uint32_t>(destination+56,static_cast<std::uint32_t>(entry.attributes)|(file.native==INVALID_HANDLE_VALUE?1U:0U));
                            memory.store<std::uint32_t>(destination+60,name_length);
                        } else memory.store<std::uint32_t>(destination+8,name_length);
                        std::memcpy(memory.access(destination+header,name_length),entry.name.data(),name_length);
                        written=required;any=true;++file.listing_position;
                        // Xbox's ten-argument API always returns a single entry.
                        // SDK callers advance by querying again, including while
                        // removing every file in an existing save directory.
                        break;
                    }
                    if(!any && result==success) result=0x80000006;
                }
            }
            memory.store<std::uint32_t>(found->second.address+0x10,result);
            trace_io(cpu,Ordinal,result,written,file.path,file.options,trace_requested,trace_offset,trace_buffer);
            io_complete(cpu,result,written);finish(cpu,cleanup,result);
        } else if constexpr(Ordinal==211 || Ordinal==218 || Ordinal==226 || Ordinal==198) {
            const auto found=handles.find(argument(cpu,0));
            constexpr unsigned cleanup=Ordinal==198?8:20;
            if(found==handles.end() || found->second.kind!=Object::Kind::file) {io_status(argument(cpu,1),invalid_handle);finish(cpu,cleanup,invalid_handle);return;}
            auto& file=*found->second.file;
            std::uint32_t result=success,written=0;
            if constexpr(Ordinal==211) result=file_information(file,argument(cpu,2),argument(cpu,3),argument(cpu,4),written);
            else if constexpr(Ordinal==226) {
                const auto type=argument(cpu,4);
                if(type==14) {
                    if(argument(cpu,3)<8) result=buffer_too_small;
                    else {
                        const auto offset=memory.load<std::uint64_t>(argument(cpu,2));
                        if(!valid_file_transfer(file,offset)) result=invalid_parameter;
                        else {file.position=offset;memory.store<std::uint64_t>(found->second.address+0x14,offset);}
                    }
                } else if(file.native==INVALID_HANDLE_VALUE) result=write_protected;
                else if(type==19 || type==20) {
                    if(argument(cpu,3)<8) result=buffer_too_small;
                    else if(!(file.access&FILE_WRITE_DATA)) result=access_denied;
                    else {
                        const auto size=memory.load<std::uint64_t>(argument(cpu,2));
                        if(size>INT64_MAX) result=invalid_parameter;
                        else if(!volume(file.path).fits(file.host_path,size)) result=0xC000007F;
                        else if(type==19) {
                            FILE_ALLOCATION_INFO information{};information.AllocationSize.QuadPart=static_cast<LONGLONG>(size);
                            if(!SetFileInformationByHandle(file.native,FileAllocationInfo,&information,sizeof(information))) result=file_error(GetLastError());
                        } else {
                            FILE_END_OF_FILE_INFO information{};information.EndOfFile.QuadPart=static_cast<LONGLONG>(size);
                            if(!SetFileInformationByHandle(file.native,FileEndOfFileInfo,&information,sizeof(information))) result=file_error(GetLastError());
                        }
                        if(result==success) update_allocation(file);
                    }
                } else if(type==13) {
                    if(argument(cpu,3)<1) result=buffer_too_small;
                    else {
                        FILE_DISPOSITION_INFO information{memory.load<std::uint8_t>(argument(cpu,2))!=0};
                        if(!SetFileInformationByHandle(file.native,FileDispositionInfo,&information,sizeof(information))) result=file_error(GetLastError());
                        else file.delete_on_close=information.DeleteFile;
                    }
                } else if(type==4) {
                    if(argument(cpu,3)<36) result=buffer_too_small;
                    else if(!(file.access&FILE_WRITE_ATTRIBUTES)) result=access_denied;
                    else {
                        FILE_BASIC_INFO information{};const auto request=argument(cpu,2);
                        information.CreationTime.QuadPart=std::bit_cast<std::int64_t>(memory.load<std::uint64_t>(request));
                        information.LastAccessTime.QuadPart=std::bit_cast<std::int64_t>(memory.load<std::uint64_t>(request+8));
                        information.LastWriteTime.QuadPart=std::bit_cast<std::int64_t>(memory.load<std::uint64_t>(request+16));
                        // FATX only accepts its creation, access and last-write fields.
                        information.FileAttributes=memory.load<std::uint32_t>(request+32);
                        if((information.CreationTime.QuadPart || information.LastAccessTime.QuadPart ||
                            information.LastWriteTime.QuadPart || information.FileAttributes) &&
                           !SetFileInformationByHandle(file.native,FileBasicInfo,&information,sizeof(information))) result=file_error(GetLastError());
                    }
                }
                else throw NativeBoundary(cpu.eip,std::format("unsupported set-file information class {}",type));
            } else if constexpr(Ordinal==218) {
                const auto output=argument(cpu,2),length=argument(cpu,3),type=argument(cpu,4);
                if(type==3) {
                    if(length<24) result=buffer_too_small;
                    else {
                        if(file.native!=INVALID_HANDLE_VALUE) {
                            ULARGE_INTEGER free{},total{};
                            if(!GetDiskFreeSpaceExW(user_root.c_str(),&free,&total,nullptr)) result=file_error(GetLastError());
                            else {
                                const auto& usage=volume(file.path);
                                memory.store<std::uint64_t>(output,usage.capacity);
                                memory.store<std::uint64_t>(output+8,std::min<std::uint64_t>(usage.available(),free.QuadPart/16384));
                                memory.store<std::uint32_t>(output+16,32);memory.store<std::uint32_t>(output+20,512);written=24;
                            }
                        } else {
                            memory.store<std::uint64_t>(output,disc->size()/2048);memory.store<std::uint64_t>(output+8,0);
                            memory.store<std::uint32_t>(output+16,1);memory.store<std::uint32_t>(output+20,2048);written=24;
                        }
                    }
                } else if(type==4) {
                    if(length<8) result=buffer_too_small;
                    else {memory.store<std::uint32_t>(output,file.native!=INVALID_HANDLE_VALUE?7:2);memory.store<std::uint32_t>(output+4,file.native!=INVALID_HANDLE_VALUE?0:0x24);written=8;}
                } else if(type==5) {
                    const std::string_view name=file.native!=INVALID_HANDLE_VALUE?"FATX":"XDVDFS";
                    if(length<12+name.size()) result=buffer_too_small;
                    else {
                        memory.store<std::uint32_t>(output,file.native!=INVALID_HANDLE_VALUE?2:0x00080000);memory.store<std::uint32_t>(output+4,file.native!=INVALID_HANDLE_VALUE?42:255);
                        memory.store<std::uint32_t>(output+8,static_cast<std::uint32_t>(name.size()));
                        std::memcpy(memory.access(output+12,name.size()),name.data(),name.size());written=12+static_cast<unsigned>(name.size());
                    }
                } else throw NativeBoundary(cpu.eip,std::format("unsupported volume information class {}",type));
            } else if constexpr(Ordinal==198) {if(file.native!=INVALID_HANDLE_VALUE && !FlushFileBuffers(file.native)) result=file_error(GetLastError());}
            trace_io(cpu,Ordinal,result,written,file.path,Ordinal==198?0:argument(cpu,4),Ordinal==198?0:argument(cpu,3));
            io_status(argument(cpu,1),result,written);finish(cpu,cleanup,result);
        } else if constexpr(Ordinal==210) {
            const auto name=object_name(argument(cpu,0));const auto relative=name?disc_path(*name):std::nullopt;
            if(name && !relative) {
                const auto path=writable_path(*name);
                if(!path) {finish(cpu,8,name_not_found);return;}
                OpenFile file;file.native=CreateFileW(path->c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
                    nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
                if(file.native==INVALID_HANDLE_VALUE) {finish(cpu,8,file_error(GetLastError()));return;}
                std::uint32_t written=0;finish(cpu,8,file_information(file,argument(cpu,1),52,34,written));return;
            }
            const auto entry=disc && relative?disc->lookup(*relative):std::nullopt;
            if(!entry) {finish(cpu,8,disc?name_not_found:no_media);return;}
            OpenFile file;file.entry=*entry;file.path=*name;
            std::uint32_t written=0;finish(cpu,8,file_information(file,argument(cpu,1),52,34,written));
        } else if constexpr(Ordinal==67 || Ordinal==69) {
            const auto name=folded(counted_string(argument(cpu,0)));
            if(name.empty() || !name.starts_with('\\')) {finish(cpu,Ordinal==67?8:4,invalid_parameter);return;}
            if constexpr(Ordinal==69) finish(cpu,4,links.erase(name)?success:name_not_found);
            else {
                const auto target=counted_string(argument(cpu,1));
                if(target.empty() || !target.starts_with('\\')) {finish(cpu,8,invalid_parameter);return;}
                const auto [entry,inserted]=links.emplace(name,target);finish(cpu,8,inserted?success:0xC0000035U);
            }
        } else if constexpr(Ordinal==203) {
            const auto name=object_name(argument(cpu,1),false);
            if(!name) {finish(cpu,8,invalid_parameter);return;}
            const auto link=links.find(folded(*name));
            if(link==links.end()) {finish(cpu,8,name_not_found);return;}
            const auto base=allocate_object();
            if(!base) {finish(cpu,8,no_memory);return;}
            const auto address=base|0x80000000U,handle=next_handle;next_handle+=4;
            auto data=std::make_shared<OpenFile>();data->link=link->second;
            const Object object{Object::Kind::link,address,nullptr,data};handles.emplace(handle,object);objects.emplace(address,object);
            memory.store<std::uint32_t>(argument(cpu,0),handle);finish(cpu,8,success);
        } else if constexpr(Ordinal==215) {
            const auto found=handles.find(argument(cpu,0));
            if(found==handles.end() || found->second.kind!=Object::Kind::link) {finish(cpu,12,invalid_handle);return;}
            const auto& target=found->second.file->link;
            const auto output=argument(cpu,1),returned=argument(cpu,2);
            const auto length=static_cast<std::uint16_t>(target.size());
            if(returned) memory.store<std::uint32_t>(returned,length);
            if(memory.load<std::uint16_t>(output+2)<length) {finish(cpu,12,buffer_too_small);return;}
            std::memcpy(memory.access(memory.load<std::uint32_t>(output+4),length),target.data(),length);
            memory.store<std::uint16_t>(output,length);finish(cpu,12,success);
        } else if constexpr(Ordinal==252 || Ordinal==253) {
            // The original menu queries its Ethernet cable before starting any
            // network stack. Read the native interfaces; never initialize MCPX.
            if constexpr(Ordinal==253) if(argument(cpu,1)) throw NativeBoundary(cpu.eip,"unsupported Ethernet initialization parameter");
            if(!ethernet_initialized || argument(cpu,0)) {
#ifdef _WIN32
                MIB_IF_TABLE2* table=nullptr;const auto result=GetIfTable2(&table);
                if(result!=NO_ERROR) {
                    if constexpr(Ordinal==253) {finish(cpu,8,static_cast<std::uint32_t>(HRESULT_FROM_WIN32(result)));return;}
                    else throw NativeBoundary(cpu.eip,"native Ethernet status query failed");
                }
                std::unique_ptr<MIB_IF_TABLE2,decltype(&FreeMibTable)> interfaces(table,FreeMibTable);
                ethernet_state=0;
                for(unsigned i=0;i<table->NumEntries;++i) {
                    const auto& link=table->Table[i];
                    if(link.Type!=IF_TYPE_ETHERNET_CSMACD || !link.InterfaceAndOperStatusFlags.HardwareInterface ||
                        link.OperStatus!=IfOperStatusUp || link.MediaConnectState!=MediaConnectStateConnected) continue;
                    const auto speed=std::min(link.TransmitLinkSpeed,link.ReceiveLinkSpeed);
                    ethernet_state=1|(speed>=100000000?2U:speed>=10000000?4U:0U);break;
                }
                // Windows does not expose duplex here; do not invent either bit.
#else
                ethernet_state=ethernet_status();
#endif
                ethernet_initialized=true;
            }
            finish(cpu,Ordinal==253?8:4,Ordinal==253?success:ethernet_state);
        } else if constexpr(Ordinal==255) {
            const auto output=argument(cpu,0),extension=argument(cpu,1),tls=argument(cpu,3),identifier=argument(cpu,4);
            if(!output || extension || argument(cpu,8)) throw NativeBoundary(cpu.eip,"thread extension or debugger-thread contract is unsupported");
            auto& thread=create(argument(cpu,5),argument(cpu,6),argument(cpu,9),argument(cpu,2),tls,argument(cpu,7)!=0);
            const auto handle=next_handle; next_handle+=4;
            handles.emplace(handle,Object{Object::Kind::thread,thread.object,&thread});
            memory.store<std::uint32_t>(output,handle);
            if(identifier) memory.store<std::uint32_t>(identifier,thread.id);
            finish(cpu,40,success);
        } else if constexpr(Ordinal==258) throw ThreadExit{argument(cpu,0)};
        else if constexpr(Ordinal==187) {
            const auto found=handles.find(argument(cpu,0));
            const auto result=found==handles.end()?invalid_handle:success;
            if(found!=handles.end()) {
                const auto address=found->second.address;
                if(found->second.kind==Object::Kind::file) trace_io(cpu,Ordinal,result,object_references[address],found->second.file->path);
                handles.erase(found);release_object(address);
            }
            finish(cpu,4,result);
        } else if constexpr(Ordinal==184) {
            const auto output=argument(cpu,0),size_pointer=argument(cpu,2),flags=argument(cpu,3),protect=argument(cpu,4);
            const auto base=memory.load<std::uint32_t>(output),size=memory.load<std::uint32_t>(size_pointer);
            if(!size || argument(cpu,1) || (flags&~(MEM_RESERVE|MEM_COMMIT|MEM_TOP_DOWN|memory_nozero)) || !(flags&(MEM_RESERVE|MEM_COMMIT))) {
                finish(cpu,20,invalid_parameter); return;
            }
            if(base && !(flags&MEM_RESERVE)) {
                const auto found=allocation(base);
                if(found==allocations.end() || !found->second.storage || base-found->first+static_cast<std::uint64_t>(size)>found->second.size) {
                    finish(cpu,20,conflicting_addresses); return;
                }
                const auto first=(base-found->first)/page,last=align_up(base-found->first+size,page)/page;
                if(!commit_virtual(found->first,found->second,first,last,protect)) {finish(cpu,20,no_memory);return;}
                memory.store<std::uint32_t>(output,base&~(page-1));
                memory.store<std::uint32_t>(size_pointer,(last-first)*page); finish(cpu,20,success); return;
            }
            const auto allocated=reserve_virtual(size,base,flags,protect);
            if(allocated) { memory.store<std::uint32_t>(output,allocated); memory.store<std::uint32_t>(size_pointer,allocations.at(allocated).size); }
            finish(cpu,20,allocated?success:(base?conflicting_addresses:no_memory));
        } else if constexpr(Ordinal==199) {
            const auto pointer=argument(cpu,0),size_pointer=argument(cpu,1),flags=argument(cpu,2);
            const auto base=memory.load<std::uint32_t>(pointer),size=memory.load<std::uint32_t>(size_pointer);
            const auto found=allocation(base);
            if(found==allocations.end() || !found->second.storage || (flags!=MEM_RELEASE && flags!=MEM_DECOMMIT) ||
                base<found->first || base-found->first>=found->second.size || size>found->second.size-(base-found->first) ||
                (flags==MEM_RELEASE && (size || base!=found->first))) { finish(cpu,12,invalid_parameter); return; }
            if(flags==MEM_RELEASE) { release_allocation(found->first); memory.store<std::uint32_t>(pointer,0); memory.store<std::uint32_t>(size_pointer,0); }
            else {
                const auto first=(base-found->first)/page;
                const auto last=size?align_up(base-found->first+size,page)/page:found->second.size/page;
                if(last>found->second.pages.size()) { finish(cpu,12,invalid_parameter); return; }
                memory.unmap_dynamic(found->first+first*page,(last-first)*page);
                if(gpu && found->first<0x10000000U) gpu->invalidate_memory(found->first+first*page,(last-first)*page);
                if(!decommit_virtual_pages(found->second.storage.get()+first*page,(last-first)*page))
                    throw NativeBoundary(cpu.eip,"native virtual-memory decommit failed");
                std::fill(found->second.pages.begin()+first,found->second.pages.begin()+last,0);
                memory.store<std::uint32_t>(pointer,found->first+first*page); memory.store<std::uint32_t>(size_pointer,(last-first)*page);
            }
            finish(cpu,12,success);
        } else if constexpr(Ordinal==178) {
            const auto address=argument(cpu,0)&0x0FFFFFFFU,size=argument(cpu,1);
            if(address>ram.size() || size>ram.size()-address) throw NativeBoundary(cpu.eip,"persistent memory range leaves native RAM");
            const auto end=align_up(address+size,page);
            for(auto cursor=address&~(page-1);size && cursor<end;cursor+=page) {
                if(argument(cpu,2)) persistent_pages.insert(cursor); else persistent_pages.erase(cursor);
            }
            finish(cpu,12);
        } else if constexpr(Ordinal==181) {
            const auto output=argument(cpu,0);
            if(!output || memory.load<std::uint32_t>(output)!=36) {finish(cpu,4,invalid_parameter);return;}
            std::uint32_t committed=0,reserved=0,vm_committed=0,pool=image.base/page,stacks=0,cache=0;
            for(const auto& [address,block]:allocations) {
                const auto pages=static_cast<std::uint32_t>(std::ranges::count_if(block.pages,[](auto value){return value!=0;}));
                committed+=pages;
                if(block.kind==AllocationKind::virtual_memory) {reserved+=block.size;vm_committed+=pages*page;}
                else if(block.kind==AllocationKind::stack) stacks+=pages;
                else if(block.kind==AllocationKind::cache) cache+=pages;
                else pool+=pages;
            }
            const auto total=static_cast<std::uint32_t>(ram.size()/page),images=align_up(image.image_size,page)/page;
            const auto used=heap_begin/page+committed;
            const std::uint32_t values[]={36,total,used<total?total-used:0U,vm_committed,reserved,cache,pool,stacks,images};
            std::memcpy(memory.access(output,sizeof(values)),values,sizeof(values));finish(cpu,4,success);
        } else if constexpr(Ordinal==37) {
            finish(cpu,4,cache_size(argument(cpu,0)));
        } else if constexpr(Ordinal==167) {
            const auto result=allocate(argument(cpu,0),page,true,argument(cpu,1));
            finish(cpu,8,result?result|0x80000000U:0U);
        } else if constexpr(Ordinal==172) {
            const auto address=argument(cpu,0)&0x0FFFFFFFU;
            const auto found=allocation(address);
            if(found==allocations.end()) {finish(cpu,8,0);return;}
            const auto base=found->first,offset=address-base;
            const auto requested=argument(cpu,1),size=requested?align_up(requested,page):found->second.size-offset;
            if((address&(page-1)) || size>found->second.size-offset) throw NativeBoundary(cpu.eip,"system-memory free crosses an allocation");
            if(gpu) gpu->invalidate_memory(address,size);
            auto block=std::move(found->second);allocations.erase(found);
            const auto first=offset/page,last=(offset+size)/page;
            if(offset) allocations.emplace(base,Allocation{offset,block.protect,{block.pages.begin(),block.pages.begin()+first},block.kind});
            if(offset+size<block.size) allocations.emplace(address+size,Allocation{block.size-offset-size,block.protect,
                {block.pages.begin()+last,block.pages.end()},block.kind});
            for(auto cursor=address;cursor<address+size;cursor+=page) persistent_pages.erase(cursor);
            finish(cpu,8,size/page);
        } else if constexpr(Ordinal==165 || Ordinal==166 || Ordinal==15) {
            const auto size=argument(cpu,0);
            const auto alignment=Ordinal==166?argument(cpu,3):page;
            const auto lowest=Ordinal==166?argument(cpu,1):0U,highest=Ordinal==166?argument(cpu,2):UINT32_MAX;
            const auto protect=Ordinal==166?argument(cpu,4):PAGE_READWRITE;
            const auto allocated=allocate(size,alignment?alignment:page,true,protect,0,lowest,highest);
            finish(cpu,Ordinal==166?20:Ordinal==15?8:4,allocated?allocated|0x80000000U:0U);
        } else if constexpr(Ordinal==171 || Ordinal==17) {
            const auto found=allocation(argument(cpu,0));
            if(found==allocations.end()) throw NativeBoundary(cpu.eip,"free of an unknown native guest allocation");
            release_allocation(found->first); finish(cpu,4);
        } else if constexpr(Ordinal==180 || Ordinal==23 || Ordinal==179) {
            const auto found=allocation(argument(cpu,0));
            const auto address=argument(cpu,0)>=0x80000000U?argument(cpu,0)&0x0FFFFFFFU:argument(cpu,0);
            finish(cpu,4,found==allocations.end()?0:Ordinal==179?found->second.pages[(address-found->first)/page]:found->second.size);
        } else if constexpr(Ordinal==182) {
            const auto found=allocation(argument(cpu,0));
            if(found==allocations.end() || argument(cpu,1)>found->second.size) throw NativeBoundary(cpu.eip,"protection change outside a guest allocation");
            const auto address=argument(cpu,0)>=0x80000000U?argument(cpu,0)&0x0FFFFFFFU:argument(cpu,0);
            const auto first=(address-found->first)/page;
            const auto last=align_up(address-found->first+argument(cpu,1),page)/page;
            if(last>found->second.pages.size()) throw NativeBoundary(cpu.eip,"protection change crosses a guest allocation");
            std::fill(found->second.pages.begin()+first,found->second.pages.begin()+last,argument(cpu,2)); finish(cpu,12);
        } else if constexpr(Ordinal==173) {
            const auto found=allocation(argument(cpu,0));
            if(found!=allocations.end() && found->second.storage)
                throw NativeBoundary(cpu.eip,"physical address requested for native pageable virtual memory");
            finish(cpu,4,argument(cpu,0)&0x0FFFFFFFU);
        }
        else if constexpr(Ordinal==217) {
            const auto base=argument(cpu,0),output=argument(cpu,1);
            const auto found=allocation(base);
            if(found==allocations.end()) { finish(cpu,8,invalid_parameter); return; }
            const auto physical=base>=0x80000000U?base&0x0FFFFFFFU:base,alias=base>=0x80000000U?base&0xF0000000U:0U;
            const auto index=(physical-found->first)/page,protect=found->second.pages[index];
            // The region starts at the queried page, not at earlier matching pages.
            auto last=index+1;
            while(last<found->second.pages.size() && found->second.pages[last]==protect) ++last;
            const std::uint32_t information[]={alias|(found->first+index*page),alias|found->first,found->second.protect,(last-index)*page,
                static_cast<std::uint32_t>(protect?MEM_COMMIT:MEM_RESERVE),protect,MEM_PRIVATE};
            std::memcpy(memory.access(output,sizeof(information)),information,sizeof(information)); finish(cpu,8,success);
        } else if constexpr(Ordinal==291) {
            const auto address=argument(cpu,0);
            memory.fill_elements<std::uint32_t>(address,0,7,false);
            memory.store<std::uint32_t>(address,0x00040001);
            memory.store<std::uint32_t>(address+8,address+8); memory.store<std::uint32_t>(address+12,address+8);
            memory.store<std::uint32_t>(address+16,UINT32_MAX); finish(cpu,4);
        } else if constexpr(Ordinal==277 || Ordinal==306) {
            const auto address=argument(cpu,0),owner=memory.load<std::uint32_t>(address+24);
            if constexpr(Ordinal==306) { if(owner && owner!=current->object) { finish(cpu,4,0); return; } }
            memory.store<std::uint32_t>(address+16,memory.load<std::uint32_t>(address+16)+1);
            while(const auto waiting=memory.load<std::uint32_t>(address+24)) {
                if(waiting==current->object) break;
                yield(ThreadState::waiting,address);
            }
            memory.store<std::uint32_t>(address+24,current->object);
            memory.store<std::uint32_t>(address+20,memory.load<std::uint32_t>(address+20)+1);
            finish(cpu,4,Ordinal==306?std::optional<std::uint64_t>{1}:std::nullopt);
        } else if constexpr(Ordinal==294) {
            const auto address=argument(cpu,0),recursion=memory.load<std::uint32_t>(address+20);
            if(!recursion || memory.load<std::uint32_t>(address+24)!=current->object)
                throw NativeBoundary(cpu.eip,"critical section released without ownership");
            memory.store<std::uint32_t>(address+20,recursion-1);
            memory.store<std::uint32_t>(address+16,memory.load<std::uint32_t>(address+16)-1);
            if(recursion==1) memory.store<std::uint32_t>(address+24,0);
            finish(cpu,4);
        } else if constexpr(Ordinal==301) {
            finish(cpu,4,dos_error(argument(cpu,0)));
        } else if constexpr(Ordinal==103) finish(cpu,0,memory.load<std::uint8_t>(cpu.fs_base+0x24));
        else if constexpr(Ordinal==104) finish(cpu,0,current->object);
        else if constexpr(Ordinal==129 || Ordinal==160 || Ordinal==161) {
            const auto prior=memory.load<std::uint8_t>(cpu.fs_base+0x24);
            memory.store<std::uint8_t>(cpu.fs_base+0x24,static_cast<std::uint8_t>(Ordinal==129?2:cpu.registers[ecx]));
            finish(cpu,0,Ordinal==161?std::nullopt:std::optional<std::uint64_t>{prior});
        } else if constexpr(Ordinal==126 || Ordinal==127) {
            auto value=performance_frequency;
            if constexpr(Ordinal==126) {
#ifdef _WIN32
                LARGE_INTEGER counter{};QueryPerformanceCounter(&counter);value=counter.QuadPart;
#else
                value=performance_clock();
#endif
            }
            finish(cpu,0,value,true);
        } else if constexpr(Ordinal==128) {
            FILETIME value; GetSystemTimeAsFileTime(&value);
            memory.store<std::uint64_t>(argument(cpu,0),(static_cast<std::uint64_t>(value.dwHighDateTime)<<32)|value.dwLowDateTime);
            finish(cpu,4);
        } else if constexpr(Ordinal==143) {
            const auto target=argument(cpu,0);
            const auto increment=static_cast<std::int32_t>(argument(cpu,1));
            const auto previous=memory.load<std::uint8_t>(target+NativeThreadAbi::base_priority);
            const auto priority=static_cast<std::uint8_t>(8+std::clamp(increment,-7,7));
            memory.store<std::uint8_t>(target+NativeThreadAbi::base_priority,priority);
            memory.store<std::uint8_t>(target+NativeThreadAbi::priority,priority);
            finish(cpu,8,static_cast<std::uint32_t>(previous)-8);
        } else if constexpr(Ordinal==124) {
            finish(cpu,4,static_cast<std::uint32_t>(memory.load<std::uint8_t>(argument(cpu,0)+NativeThreadAbi::base_priority))-8);
        } else if constexpr(Ordinal==144) {
            const auto target=argument(cpu,0);
            const auto found=std::ranges::find_if(threads,[&](const auto& thread){return thread->object==target;});
            if(found==threads.end()) throw NativeBoundary(cpu.eip,"disable-boost target is not a native thread");
            const auto previous=memory.load<std::uint8_t>(target+NativeThreadAbi::disable_boost);
            memory.store<std::uint8_t>(target+NativeThreadAbi::disable_boost,argument(cpu,1)!=0);
            finish(cpu,8,previous?1U:0U);
        } else if constexpr(Ordinal==224 || Ordinal==231) {
            const auto handle=argument(cpu,0),output=argument(cpu,1);
            const auto found=handles.find(handle);
            Thread* target=handle==0xFFFFFFFEU?current:found!=handles.end() && found->second.kind==Object::Kind::thread?found->second.thread:nullptr;
            if(!target) {finish(cpu,8,invalid_handle);return;}
            const auto previous=target->suspend_count;
            if constexpr(Ordinal==231) {
                if(previous==127) {finish(cpu,8,0xC000004A);return;}
                ++target->suspend_count;
            } else if(previous) --target->suspend_count;
            target->suspended=target->suspend_count!=0;
            memory.store<std::uint8_t>(target->object+NativeThreadAbi::suspend_count,static_cast<std::uint8_t>(target->suspend_count));
            if(output) memory.store<std::uint32_t>(output,previous);
            finish(cpu,8,success);
            if(target==current && target->suspended) yield();
        } else if constexpr(Ordinal==151) {
            const auto end=std::chrono::steady_clock::now()+std::chrono::microseconds(argument(cpu,0));
            while(std::chrono::steady_clock::now()<end) _mm_pause();
            finish(cpu,4);
        } else if constexpr(Ordinal==99) {
            const auto interval=std::bit_cast<std::int64_t>(memory.load<std::uint64_t>(argument(cpu,2)));
            if(argument(cpu,0)>1) {finish(cpu,12,invalid_parameter);return;}
            const bool alertable=argument(cpu,1) && argument(cpu,0)==1;
            AlertableWait mode(*current,alertable);
            const auto due=due_time(interval);
            for(;;) {
                if(alertable) {dispatch_io();if(deliver_apcs()){finish(cpu,12,0xC0);return;}}
                current->wait_kind=WaitKind::delay;yield(ThreadState::waiting,0,due);
                if(alertable) {dispatch_io();if(deliver_apcs()){finish(cpu,12,0xC0);return;}}
                if(std::chrono::steady_clock::now()>=due) break;
            }
            finish(cpu,12,success);
        } else if constexpr(Ordinal==238) { yield(); finish(cpu,0,success); }
        else if constexpr(Ordinal==107) {
            const auto address=argument(cpu,0);
            memory.fill_elements<std::uint32_t>(address,0,7,false);
            memory.store<std::uint16_t>(address,19);
            memory.store<std::uint32_t>(address+4,address+4); memory.store<std::uint32_t>(address+8,address+4);
            memory.store<std::uint32_t>(address+12,argument(cpu,1)); memory.store<std::uint32_t>(address+16,argument(cpu,2));
            finish(cpu,12);
        } else if constexpr(Ordinal==108 || Ordinal==112 || Ordinal==113) {
            const auto address=argument(cpu,0),value=argument(cpu,1);
            if constexpr(Ordinal==108) {
                if(value>1) throw NativeBoundary(cpu.eip,"invalid event type");
                dispatcher(address,value,16,argument(cpu,2)!=0); finish(cpu,12);
            } else if constexpr(Ordinal==112) {
                const auto limit=argument(cpu,2);
                if(static_cast<std::int32_t>(value)<0 || value>limit || static_cast<std::int32_t>(limit)<=0)
                    throw NativeBoundary(cpu.eip,"invalid semaphore initialization");
                dispatcher(address,5,20,value); memory.store<std::uint32_t>(address+16,limit); finish(cpu,12);
            } else {
                if(value>1) throw NativeBoundary(cpu.eip,"invalid timer type");
                timers.erase(address); dispatcher(address,8+value,40,0);
                memory.store<std::uint32_t>(address+24,address+24); memory.store<std::uint32_t>(address+28,address+24); finish(cpu,8);
            }
        } else if constexpr(Ordinal==119) finish(cpu,12,queue_dpc(argument(cpu,0),argument(cpu,1),argument(cpu,2)));
        else if constexpr(Ordinal==137) {
            const auto address=argument(cpu,0);
            const bool queued=memory.load<std::uint8_t>(address+2)!=0;
            std::erase(dpcs,address); memory.store<std::uint8_t>(address+2,0); finish(cpu,4,queued);
        } else if constexpr(Ordinal==149 || Ordinal==150) {
            const auto address=argument(cpu,0),period=Ordinal==150?argument(cpu,3):0U;
            const auto dpc=argument(cpu,Ordinal==150?4:3);
            const auto raw=static_cast<std::uint64_t>(argument(cpu,1))|(static_cast<std::uint64_t>(argument(cpu,2))<<32);
            if(static_cast<std::int32_t>(period)<0) throw NativeBoundary(cpu.eip,"negative timer period");
            const auto due=due_time(std::bit_cast<std::int64_t>(raw)); const bool replaced=timers.contains(address);
            timers.insert_or_assign(address,Timer{due,period,dpc});
            memory.store<std::uint32_t>(address+4,0); memory.store<std::uint8_t>(address+3,1);
            memory.store<std::uint8_t>(address+1,static_cast<std::int64_t>(raw)>0);
            const auto relative=std::chrono::duration_cast<std::chrono::nanoseconds>(due-started).count()/100;
            memory.store<std::uint64_t>(address+16,static_cast<std::uint64_t>(relative));
            memory.store<std::uint32_t>(address+32,dpc); memory.store<std::uint32_t>(address+36,period);
            finish(cpu,Ordinal==150?20:16,replaced);
        } else if constexpr(Ordinal==97) {
            const auto address=argument(cpu,0); const bool cancelled=timers.erase(address)!=0;
            memory.store<std::uint8_t>(address+3,0); finish(cpu,4,cancelled);
        } else if constexpr(Ordinal==145) {
            const auto address=argument(cpu,0),prior=memory.load<std::uint32_t>(address+4);
            signal(address,1,static_cast<std::int32_t>(argument(cpu,1)));finish(cpu,12,prior);
        } else if constexpr(Ordinal==189 || Ordinal==193) {
            const auto attributes=argument(cpu,1),initial=argument(cpu,Ordinal==189?3:2);
            if(attributes && memory.load<std::uint32_t>(attributes+4)) throw NativeBoundary(cpu.eip,"named dispatcher objects require namespace support");
            if constexpr(Ordinal==189) {if(argument(cpu,2)>1) {finish(cpu,16,invalid_parameter);return;}}
            else if(static_cast<std::int32_t>(initial)<0 || static_cast<std::int32_t>(argument(cpu,3))<=0 || initial>argument(cpu,3)) {
                finish(cpu,16,invalid_parameter); return;
            }
            const auto base=allocate_object();
            if(!base) {finish(cpu,16,no_memory);return;}
            const auto address=base|0x80000000U,handle=next_handle; next_handle+=4;
            if constexpr(Ordinal==189) dispatcher(address,argument(cpu,2),16,initial!=0);
            else {dispatcher(address,5,20,initial);memory.store<std::uint32_t>(address+16,argument(cpu,3));}
            const Object object{Ordinal==189?Object::Kind::event:Object::Kind::semaphore,address};
            objects.emplace(address,object); handles.emplace(handle,object);
            memory.store<std::uint32_t>(argument(cpu,0),handle); finish(cpu,16,success);
        } else if constexpr(Ordinal==225 || Ordinal==186 || Ordinal==222) {
            const auto found=handles.find(argument(cpu,0));
            constexpr auto kind=Ordinal==222?Object::Kind::semaphore:Object::Kind::event;
            const auto cleanup=Ordinal==222?12:Ordinal==225?8:4;
            if(found==handles.end() || found->second.kind!=kind) {finish(cpu,cleanup,invalid_handle);return;}
            const auto address=found->second.address,prior=memory.load<std::uint32_t>(address+4);
            if constexpr(Ordinal==222) {
                const auto increment=argument(cpu,1),limit=memory.load<std::uint32_t>(address+16);
                if(static_cast<std::int32_t>(increment)<=0 || static_cast<std::uint64_t>(prior)+increment>limit) {finish(cpu,12,0xC0000047);return;}
                signal(address,prior+increment);
            } else signal(address,Ordinal==225?1:0);
            if constexpr(Ordinal!=186) {const auto previous=argument(cpu,Ordinal==222?2:1);if(previous) memory.store<std::uint32_t>(previous,prior);}
            finish(cpu,cleanup,success);
        } else if constexpr(Ordinal==232) {
            const auto routine=argument(cpu,0),status=argument(cpu,1);
            const auto result=memory.load<std::uint32_t>(status);
            const std::array arguments{(result>>30)==3?dos_error(result):0U,memory.load<std::uint32_t>(status+4),status};
            user_callback(cpu,routine,arguments);finish(cpu,12);
        } else if constexpr(Ordinal==159 || Ordinal==158 || Ordinal==233 || Ordinal==234) {
            std::array<std::uint32_t,64> addresses{}; unsigned count=1; bool all=false,alertable;
            std::uint32_t interval;
            if constexpr(Ordinal==158) {
                count=argument(cpu,0); if(!count || count>64 || argument(cpu,2)>1) {finish(cpu,32,invalid_parameter);return;}
                for(unsigned i=0;i<count;++i) addresses[i]=memory.load<std::uint32_t>(argument(cpu,1)+i*4);
                all=argument(cpu,2)==0; alertable=argument(cpu,5)!=0 && argument(cpu,4)==1; interval=argument(cpu,6);
            } else if constexpr(Ordinal==159) {addresses[0]=argument(cpu,0);alertable=argument(cpu,3)!=0 && argument(cpu,2)==1;interval=argument(cpu,4);}
            else {
                const auto found=handles.find(argument(cpu,0));
                if(found==handles.end()) {finish(cpu,Ordinal==233?12:16,invalid_handle);return;}
                if(found->second.kind==Object::Kind::link) {finish(cpu,Ordinal==233?12:16,0xC0000024);return;}
                addresses[0]=found->second.address+(found->second.kind==Object::Kind::file?0x38:0);
                alertable=argument(cpu,Ordinal==233?1:2)!=0; interval=argument(cpu,Ordinal==233?2:3);
                if constexpr(Ordinal==234) alertable &=argument(cpu,1)==1;
            }
            const auto result=wait(std::span(addresses).first(count),all,interval,alertable);
            finish(cpu,Ordinal==158?32:Ordinal==159?20:Ordinal==233?12:16,result);
        } else if constexpr(Ordinal==246) {
            const auto found=handles.find(argument(cpu,0));
            if(found==handles.end()) {finish(cpu,12,invalid_handle);return;}
            const auto type=argument(cpu,1);
            const auto expected=found->second.kind==Object::Kind::thread?thread_type:found->second.kind==Object::Kind::event?event_type:
                found->second.kind==Object::Kind::semaphore?semaphore_type:found->second.kind==Object::Kind::file?file_type:0;
            if(type && type!=expected) {finish(cpu,12,0xC0000024);return;}
            ++object_references[found->second.address]; memory.store<std::uint32_t>(argument(cpu,2),found->second.address); finish(cpu,12,success);
        } else if constexpr(Ordinal==250) {
            const auto address=cpu.registers[ecx];
            const auto found=object_references.find(address);
            if(found==object_references.end() || !found->second) throw NativeBoundary(cpu.eip,"object dereferenced without a native reference");
            --found->second;release_object(address);finish(cpu,0);
        } else if constexpr(Ordinal==2) {
            const auto option=argument(cpu,1),parameter=argument(cpu,2);
            if(option==6) // AV_PACK_STANDARD | AV_STANDARD_NTSC_M | AV_FLAGS_60Hz.
                memory.store<std::uint32_t>(argument(cpu,3),0x00400101|(host.aspect?0x00010000U:0U));
            else if(option==11 && parameter<=5) flicker_filter=parameter;
            else if(option==14) luma_filter=parameter!=0;
            else throw NativeBoundary(cpu.eip,"native TV encoder option is unbound");
            // Preserve encoder controls. The D3D11 image is taken before the
            // original console's analog television filtering stage.
            finish(cpu,16);
        } else if constexpr(Ordinal==24) {
            const auto index=argument(cpu,0);
            // The compatibility profile owns these settings; they are not a dump
            // of the original machine's EEPROM or cryptographic keys.
            constexpr std::uint32_t language=1; // English.
            const auto video=host.aspect?0x00010000U:0U,bias=static_cast<std::uint32_t>(local_time_bias());
            if(index==0xFF) {
                // The whole user-settings block. XAPI 305965 reads its time zone
                // to show save times locally. The bias already includes daylight
                // saving, so the transition dates stay empty.
                std::array<std::uint32_t,24> settings{};
                settings[1]=bias;settings[12]=language;settings[13]=video;
                const auto length=argument(cpu,4);if(length) memory.store<std::uint32_t>(length,sizeof(settings));
                if(argument(cpu,3)<sizeof(settings)) {finish(cpu,20,buffer_too_small);return;}
                memory.store<std::uint32_t>(argument(cpu,1),REG_BINARY);
                std::memcpy(memory.access(argument(cpu,2),sizeof(settings)),settings.data(),sizeof(settings));
                finish(cpu,20,success);return;
            }
            std::optional<std::uint32_t> value;
            if(index==0) value=bias;
            else if(index==7) value=language;
            else if(index==8) value=video;
            else if(index==9 || index==10 || index==17) value=0; // Stereo, no parental restriction.
            else if(index==0x103) value=0x00400100; // NTSC-M factory AV region.
            else if(index==0x104) value=1; // North American game region.
            if(!value) {finish(cpu,20,0xC0000034);return;}
            const auto length=argument(cpu,4); if(length) memory.store<std::uint32_t>(length,4);
            if(argument(cpu,3)<4) {finish(cpu,20,0xC0000023);return;}
            memory.store<std::uint32_t>(argument(cpu,1),REG_DWORD); memory.store<std::uint32_t>(argument(cpu,2),*value); finish(cpu,20,success);
        } else if constexpr(Ordinal==335 || Ordinal==336 || Ordinal==337) {
            const auto address=argument(cpu,0);Sha1 sha;
            auto storage=memory.access(address,sizeof(sha));std::memcpy(&sha,storage,sizeof(sha));
            if constexpr(Ordinal==335) sha.reset();
            else if constexpr(Ordinal==336) {
                const auto length=argument(cpu,2);
                if(length) sha.update(Bytes(static_cast<const std::byte*>(memory.access(argument(cpu,1),length)),length));
            } else {
                auto output=memory.access(argument(cpu,1),20);const auto digest=sha.finish();
                std::memcpy(storage,&sha,sizeof(sha));std::memcpy(output,digest.data(),digest.size());
                finish(cpu,8);return;
            }
            std::memcpy(storage,&sha,sizeof(sha));finish(cpu,Ordinal==335?4:12);
        } else if constexpr(Ordinal==340) {
            const auto span=[&](unsigned pointer,unsigned size,std::uint32_t limit=UINT32_MAX) {
                const auto length=std::min(argument(cpu,size),limit);
                return length?Bytes(static_cast<const std::byte*>(memory.access(argument(cpu,pointer),length)),length):Bytes{};
            };
            auto output=memory.access(argument(cpu,6),20);
            const auto digest=xbox_hmac(span(0,1,64),span(2,3),span(4,5));
            std::memcpy(output,digest.data(),digest.size());finish(cpu,28);
        } else if constexpr(Ordinal==260 || Ordinal==308) {
            finish(cpu,12,convert_string(cpu,Ordinal==260));
        } else if constexpr(Ordinal==289) {
            const auto output=argument(cpu,0),source=argument(cpu,1); unsigned length=0;
            if(source) while(length<65534 && memory.load<std::uint8_t>(source+length)) ++length;
            memory.store<std::uint16_t>(output,static_cast<std::uint16_t>(length));
            memory.store<std::uint16_t>(output+2,static_cast<std::uint16_t>(source?length+1:0));
            memory.store<std::uint32_t>(output+4,source);finish(cpu,8);
        } else if constexpr(Ordinal==279) {
            const auto first=argument(cpu,0),second=argument(cpu,1),insensitive=argument(cpu,2);
            const auto length=memory.load<std::uint16_t>(first); bool equal=length==memory.load<std::uint16_t>(second);
            const auto a=memory.load<std::uint32_t>(first+4),b=memory.load<std::uint32_t>(second+4);
            const auto upper=[](std::uint8_t ch) {return ch>='a' && ch<='z'?ch-32:ch;};
            for(unsigned i=0;equal && i<length;++i) {
                const auto x=memory.load<std::uint8_t>(a+i),y=memory.load<std::uint8_t>(b+i);
                equal=insensitive?upper(x)==upper(y):x==y;
            }
            finish(cpu,12,equal);
        } else if constexpr(Ordinal==269) {
            const auto address=argument(cpu,0),length=argument(cpu,1),pattern=argument(cpu,2);
            unsigned matched=0;
            while(length-matched>=4 && memory.load<std::uint32_t>(address+matched)==pattern) matched+=4;
            finish(cpu,12,matched);
        } else if constexpr(Ordinal==304 || Ordinal==305) {
            if constexpr(Ordinal==305) {
                const auto time=memory.load<std::uint64_t>(argument(cpu,0));
                const FILETIME value{static_cast<DWORD>(time),static_cast<DWORD>(time>>32)}; SYSTEMTIME system{};
                if(!FileTimeToSystemTime(&value,&system)) throw NativeBoundary(cpu.eip,"invalid guest system time");
                const std::uint16_t fields[]={system.wYear,system.wMonth,system.wDay,system.wHour,system.wMinute,system.wSecond,system.wMilliseconds,system.wDayOfWeek};
                std::memcpy(memory.access(argument(cpu,1),sizeof(fields)),fields,sizeof(fields)); finish(cpu,8);
            } else {
                const auto address=argument(cpu,0);
                const SYSTEMTIME system{memory.load<std::uint16_t>(address),memory.load<std::uint16_t>(address+2),
                    memory.load<std::uint16_t>(address+14),memory.load<std::uint16_t>(address+4),memory.load<std::uint16_t>(address+6),
                    memory.load<std::uint16_t>(address+8),memory.load<std::uint16_t>(address+10),memory.load<std::uint16_t>(address+12)};
                FILETIME time{}; const bool valid_time=SystemTimeToFileTime(&system,&time)!=0;
                if(valid_time) memory.store<std::uint64_t>(argument(cpu,1),(static_cast<std::uint64_t>(time.dwHighDateTime)<<32)|time.dwLowDateTime);
                finish(cpu,8,valid_time);
            }
        }
        else if constexpr(Ordinal==47) {
            const auto registration=argument(cpu,0);
            memory.access(registration,16);
            std::erase(shutdown_registrations,registration);
            if(argument(cpu,1)) shutdown_registrations.push_back(registration);
            std::ranges::sort(shutdown_registrations,[&](auto a,auto b) {
                return static_cast<std::int32_t>(memory.load<std::uint32_t>(a+4))>static_cast<std::int32_t>(memory.load<std::uint32_t>(b+4));
            });
            auto previous=shutdown_head;
            for(const auto item : shutdown_registrations) {
                const auto link=item+8;
                memory.store<std::uint32_t>(previous,link); memory.store<std::uint32_t>(link+4,previous); previous=link;
            }
            memory.store<std::uint32_t>(previous,shutdown_head); memory.store<std::uint32_t>(shutdown_head+4,previous);
            finish(cpu,8);
        }
        else if constexpr(Ordinal==49) throw NativeBoundary(cpu.eip,std::format("guest requested firmware action {}",argument(cpu,0)));
    }
    BootResult run(std::uint32_t budget,std::uint32_t break_address,std::uint32_t break_hit) {
        if(scheduler) throw std::runtime_error("A native Xbox instance can boot only once");
        if(IsThreadAFiber()) scheduler=GetCurrentFiber();
        else { scheduler=ConvertThreadToFiberEx(nullptr,FIBER_FLAG_FLOAT_SWITCH); converted=scheduler!=nullptr; }
        if(!scheduler) throw std::runtime_error("Cannot enter native Xbox scheduler");
        live=budget==0;
        diagnostic.remaining=live?UINT64_MAX:budget;
        diagnostic.break_address=break_address;diagnostic.break_hit=break_hit;
        create(image.entry,0,0,image.stack_commit,0,false,true);
        const auto deadline=live?std::chrono::steady_clock::time_point::max():std::chrono::steady_clock::now()+std::chrono::seconds(30);
        while(boundary.empty()) {
            PerfScope scheduler_scope(host.performance,PerfPhase::scheduler);
            Thread* selected=nullptr;
            unsigned selected_priority=0;
            std::size_t selected_index=0;
            auto earliest=std::chrono::steady_clock::time_point::max();
            bool pending=false;
            const auto now=std::chrono::steady_clock::now();
            if(now>=deadline) { boundary="Native boot wall-clock budget exhausted"; break; }
            if(reap_threads) retire_threads();
            try {
                if(host.poll && !host.poll(simulation_steps)) {boundary="Native window closed";break;}
                dispatch_io();
                complete_feedback();
                dispatch_timers();
                dispatch_video(std::chrono::steady_clock::now());
                if(!dpcs.empty()) for(auto& candidate:threads) if(candidate->state!=ThreadState::ended && !candidate->suspended) {
                    dispatch_dpcs(*candidate);break;
                }
            } catch(const std::exception& error) {boundary=error.what();break;}
            resolve_waits(now); // Also observes dispatcher state written by the guest itself.
            for(std::size_t offset=0;offset<threads.size();++offset) {
                const auto index=(next_runnable+offset)%threads.size();
                auto& candidate=threads[index];
                if(candidate->state==ThreadState::ended || candidate->suspended) continue;
                pending=true;
                if(candidate->state==ThreadState::waiting) {
                    if(candidate->wait_kind!=WaitKind::objects && (candidate->due<=now || apc_ready(*candidate) ||
                       (candidate->wait_kind==WaitKind::critical && !memory.load<std::uint32_t>(candidate->wait_object+24))))
                        candidate->state=ThreadState::ready;
                    else { earliest=std::min(earliest,candidate->due); continue; }
                }
                const auto priority=memory.load<std::uint8_t>(candidate->object+NativeThreadAbi::priority);
                if(!selected || priority>selected_priority) {
                    selected=candidate.get();selected_priority=priority;selected_index=index;
                }
            }
            if(selected) next_runnable=(selected_index+1)%threads.size();
            for(const auto& [address,timer]:timers) earliest=std::min(earliest,timer.due);
            if(pending_io_count) earliest=std::min(earliest,now+std::chrono::milliseconds(1));
            if(host.vblank_callback_slot && memory.load<std::uint32_t>(host.vblank_callback_slot))
                earliest=std::min(earliest,video_started+std::chrono::nanoseconds(((video_ticks+1)*1000000000+59)/60));
            if(!selected) {
                if(!pending) break;
                if(earliest==std::chrono::steady_clock::time_point::max()) { boundary="All native guest threads are waiting without a signal source"; break; }
                if(host.idle) {PerfScope idle(host.performance,PerfPhase::pacing);host.idle(earliest);}
                else Sleep(1);
                continue;
            }
            current=selected; clock_data();
            quantum_due=std::chrono::steady_clock::now()+std::chrono::milliseconds(1);
            diagnostic_guest(&selected->cpu);
            {PerfScope guest_scope(host.performance,PerfPhase::guest);SwitchToFiber(selected->fiber);}
            diagnostic_guest(nullptr);
            if(selected->boosted && selected->state==ThreadState::ready) {
                const auto object=selected->object;
                const auto base=memory.load<std::uint8_t>(object+NativeThreadAbi::base_priority);
                const auto priority=memory.load<std::uint8_t>(object+NativeThreadAbi::priority);
                if(priority>base) memory.store<std::uint8_t>(object+NativeThreadAbi::priority,priority-1);
                selected->boosted=priority>base+1;
            }
        }
        BootResult result;
        result.simulation_steps=simulation_steps;result.timing_epochs=timing_epochs;
        if(simulation_steps) result.simulation_ms=std::chrono::duration<double,std::milli>(timing_finished-timing_started).count();
        if(gpu) {
            gpu->cancel_capture("Execution stopped before the captured frame completed: "+boundary);
            const auto stats=gpu->stats();
            result.draws=stats.draws;result.frames=stats.flips;result.submissions=stats.submissions;result.vertices=stats.vertices;
            result.blits=stats.blits;result.graphics_callbacks=stats.callbacks;
            result.adapter=graphics->adapter();
            if(!host.capture.empty() && (stats.draws || stats.clears || stats.flips)) try {
                gpu->snapshot();save_png(graphics->readback(),host.capture,true);result.capture_written=true;
            } catch(const std::exception& error) {result.capture_error=error.what();}
        }
        if(!host.capture.empty() && !result.capture_written && result.capture_error.empty())
            result.capture_error="Execution stopped before a frame was available for the requested screenshot";
        result.entry_returned=entry_returned; result.main_reached=dispatcher_entered;result.apcs_delivered=apcs_delivered;
        result.io.assign(io_trace.begin(),io_trace.end());
        result.last_failed_allocation=last_failed_allocation;
        if(!live || (!boundary.empty() && boundary!="Native window closed")) {
            result.allocations.reserve(allocations.size());
            for(const auto& [address,block]:allocations)
                result.allocations.push_back({address,block.size,static_cast<std::uint32_t>(std::ranges::count_if(block.pages,[](auto protect){return protect!=0;})*page),block.protect});
        }
        result.threads_created=next_thread/4-1;
        result.vblank_callbacks=vblank_callbacks;
        for(const auto& thread:threads) {
            const auto state=std::array{"ready","running","waiting","ended"}[static_cast<unsigned>(thread->state)];
            result.threads.push_back({thread->id,thread->routine,thread->system,thread->cpu.eip,
                thread->cpu.registers[esp],thread->wait_object,state,thread->suspended,
                memory.load<std::uint32_t>(thread->object+NativeThreadAbi::optional_callbacks)});
        }
        result.boundary=boundary; result.diagnostic=diagnostic; result.service_calls=service_calls;
        if(current) { result.cpu=current->cpu; result.active_thread=current->id; }
        if(!boundary.empty() && boundary!="Native window closed") {
            try {result.failure_context=failure_report(result.cpu);}
            catch(...) {result.failure_context="{\"error\":\"Failure context could not be collected\"}";}
            diagnostic_record("{\"type\":\"failure_context\",\"context\":"+result.failure_context+'}');
        }
        const auto stack=result.cpu.registers[esp];
        if(stack<ram.size()) {
            result.stack_word_count=static_cast<std::uint32_t>(std::min<std::size_t>(result.stack_words.size(),(ram.size()-stack)/4));
            for(unsigned i=0;i<result.stack_word_count;++i) result.stack_words[i]=memory.load<std::uint32_t>(stack+i*4);
        }
        result.cpu.kernel=nullptr; result.cpu.diagnostic=nullptr; result.cpu.clock=nullptr; result.cpu.preempt=nullptr;result.cpu.dispatcher_entered=nullptr;
        // Resume sleeping native stacks with cancellation so their C++ and floating
        // scopes unwind before DeleteFiber releases host stacks.
        stopping=true;
        for(auto& thread : threads) if(thread->state!=ThreadState::ended) { current=thread.get(); SwitchToFiber(thread->fiber); }
        return result;
    }
};
Xbox::Xbox(Xbe& image,Memory& memory,std::span<std::byte> ram,const std::filesystem::path& disc,XboxHost host):state_(std::make_unique<State>(image,memory,ram,disc,std::move(host))) {}
Xbox::~Xbox()=default;
std::string check_services(Xbe& image,const std::filesystem::path& disc,const std::filesystem::path& output) {
    if(!image.supported() || std::filesystem::exists(output))
        throw std::runtime_error("Service checks require the verified XBE and a fresh output directory");
    std::filesystem::create_directories(output);
    std::vector<std::byte> ram(64*1024*1024);
    image.load_into_ram(ram);Memory memory(0,ram);
    XboxHost host;host.storage=output/"storage";
    Xbox xbox(image,memory,ram,disc,std::move(host));auto& s=*xbox.state_;
    Xbox::State::Thread issuer;issuer.host=&s;issuer.state=Xbox::State::ThreadState::running;s.current=&issuer;
    const auto scratch=s.allocate(2*page,page,true,PAGE_READWRITE);
    if(!scratch) throw std::runtime_error("Service diagnostic workspace allocation failed");
    unsigned checks=0;
    const auto require=[&](bool value,std::string_view name) {
        ++checks;if(!value) throw std::runtime_error("Native service check failed: "+std::string(name));
    };
    const auto call=[&](unsigned ordinal,std::initializer_list<std::uint32_t> arguments) {
        auto& cpu=issuer.cpu;cpu.kernel=&s.services;cpu.registers[esp]=scratch+0x800;cpu.eip=image.entry;
        memory.store<std::uint32_t>(cpu.registers[esp],return_sentinel);
        unsigned index=1;for(auto value:arguments) memory.store<std::uint32_t>(cpu.registers[esp]+index++*4,value);
        s.services.entries.at(ordinal)(&s,cpu,memory);
        require(cpu.eip==return_sentinel && cpu.registers[esp]==scratch+0x804+arguments.size()*4,"service return ABI");
        return cpu.registers[eax];
    };
    {
        using State=Xbox::State;
        if(IsThreadAFiber()) s.scheduler=GetCurrentFiber();
        else {s.scheduler=ConvertThreadToFiberEx(nullptr,FIBER_FLAG_FLOAT_SWITCH);s.converted=s.scheduler!=nullptr;}
        require(s.scheduler!=nullptr,"create dispatcher diagnostic scheduler");
        struct Waiter {
            State& host;std::span<const std::uint32_t> objects;bool all;State::Thread thread{};
            std::uint32_t result=UINT32_MAX;void* fiber=nullptr;
            ~Waiter() {if(fiber) DeleteFiber(fiber);}
            static void WINAPI run(void* arg) {
                auto& w=*static_cast<Waiter*>(arg);
                w.result=w.host.wait(w.objects,w.all,0,false);
                SwitchToFiber(w.host.scheduler);
            }
        };
        const auto exercise=[&](auto&& set,std::span<const std::uint32_t> a,bool all_a,unsigned result_a,
                                 std::span<const std::uint32_t> b,bool all_b,unsigned result_b) {
            Waiter first{s,a,all_a},second{s,b,all_b};
            const auto resume=[&](Waiter& w) {s.current=&w.thread;SwitchToFiber(w.fiber);s.current=&issuer;};
            for(auto* w:{&first,&second}) {
                w->thread.object=scratch+(w==&first?0x1000:0x1200);
                memory.store<std::uint8_t>(w->thread.object+NativeThreadAbi::base_priority,8);
                memory.store<std::uint8_t>(w->thread.object+NativeThreadAbi::priority,8);
                memory.store<std::uint8_t>(w->thread.object+NativeThreadAbi::disable_boost,w==&second);
                w->thread.tib=scratch;w->fiber=CreateFiberEx(0,256*1024,FIBER_FLAG_FLOAT_SWITCH,Waiter::run,w);
                require(w->fiber!=nullptr,"allocate waiter fiber");resume(*w);
            }
            require(s.object_waiters.size()==2,"both guest waits block before signal");
            set();
            require(first.thread.state==State::ThreadState::ready && second.thread.state==State::ThreadState::ready,
                "signals release both registered waiters before either executes");
            resume(second);resume(first);
            require(first.result==result_a && second.result==result_b && s.object_waiters.empty(),"wait results survive reverse resume order");
        };
        const auto make_event=[&](unsigned type) {
            require(call(189,{scratch,0,type,0})==success,"create diagnostic event");
            return memory.load<std::uint32_t>(scratch);
        };
        const auto sync=make_event(1),notify=make_event(0);
        const auto sync_obj=s.handles.at(sync).address,notify_obj=s.handles.at(notify).address;
        const std::array single{sync_obj},notification{notify_obj};
        const std::array both{sync_obj,notify_obj};
        exercise([&] {
            require(call(145,{sync_obj,0,0})==0 && call(225,{sync,scratch+4})==success && memory.load<std::uint32_t>(scratch+4)==0,
                "each synchronization signal consumes one released wait");
        },single,false,0,single,false,0);
        exercise([&] {
            call(145,{notify_obj,2,0});call(186,{notify});
            require(memory.load<std::uint8_t>(scratch+0x1000+NativeThreadAbi::priority)==10 &&
                    memory.load<std::uint8_t>(scratch+0x1200+NativeThreadAbi::priority)==8,"event increment respects disabled boosts");
        },both,false,1,notification,false,0);
        exercise([&] {
            call(225,{sync,0});
            require(memory.load<std::uint32_t>(sync_obj+4)==1,"incomplete wait-all preserves signalled event");
            call(225,{notify,0});call(186,{notify});
            require(memory.load<std::uint32_t>(sync_obj+4)==0,"completed wait-all consumes synchronization event");
        },both,true,0,notification,false,0);
        require(call(193,{scratch,0,0,2})==success,"create zero-count semaphore");
        const auto semaphore=memory.load<std::uint32_t>(scratch);
        const std::array semaphore_object{s.handles.at(semaphore).address};
        exercise([&] {call(222,{semaphore,2,0});},semaphore_object,false,0,semaphore_object,false,0);
        require(memory.load<std::uint32_t>(semaphore_object[0]+4)==0,"each released semaphore wait consumes one count");
        call(187,{semaphore});
        // A pending user APC must not hide an object that is already signalled.
        call(225,{sync,0});issuer.apcs.push_back({image.entry,0,0});
        require(call(234,{sync,1,1,0})==success && issuer.apcs.size()==1 && memory.load<std::uint32_t>(sync_obj+4)==0,
            "signalled object satisfies an alertable wait before pending APCs");
        issuer.apcs.clear();
        call(187,{sync});call(187,{notify});
    }
    {
        // The original FileTimeToLocalFileTime reads the console time zone.
        constexpr std::uint64_t utc=132537600000000000ULL;
        memory.store<std::uint64_t>(scratch+0x600,utc);
        auto& cpu=issuer.cpu;cpu.kernel=&s.services;cpu.registers[esp]=scratch+0x1800;
        memory.store<std::uint32_t>(scratch+0x1800,return_sentinel);
        memory.store<std::uint32_t>(scratch+0x1804,scratch+0x600);memory.store<std::uint32_t>(scratch+0x1808,scratch+0x608);
        invoke_native(cpu,memory,0x00305F17);
        require(cpu.eip==return_sentinel && cpu.registers[eax]==1 &&
            memory.load<std::uint64_t>(scratch+0x608)==utc-static_cast<std::uint64_t>(std::int64_t(local_time_bias())*600000000),
            "original local-time conversion uses the host time zone");
    }
    {
        // Original pad reader, octagon and curve (23F590), fed by an SDL gamepad.
        VirtualPad pad;Input pads(false,true,pad.id);s.input=&pads;
        auto& cpu=issuer.cpu;cpu.kernel=&s.services;
        using Stick=std::pair<int,int>;
        const auto run=[&](std::uint32_t entry) {
            cpu.registers[esp]=scratch+0x1800;memory.store<std::uint32_t>(scratch+0x1800,return_sentinel);
            invoke_native(cpu,memory,entry);require(cpu.eip==return_sentinel,"original stick routine returns");
        };
        const auto point=[&](std::uint32_t address) {
            const auto axis=[&](unsigned index) {return int(static_cast<std::int8_t>(memory.load<std::uint8_t>(address+index)));};
            return Stick{axis(0),axis(1)};
        };
        const auto sticks=[&](int x,int y) {
            for(int stick:{0,2}) {pad.axis(stick,static_cast<std::int16_t>(x));pad.axis(stick+1,static_cast<std::int16_t>(-y));}
            std::this_thread::sleep_for(std::chrono::milliseconds(9));run(0x0023F590);
            return std::array{point(0x00891ECA),point(0x00891ECC)};
        };
        // The same octagon and curve applied directly to a GameCube pad value.
        const auto gamecube=[&](int x,int y,double range,std::uint32_t octagon) {
            const auto unit=[&](int value) {return static_cast<std::uint8_t>(std::lround(value*range/32767));};
            memory.store<std::uint8_t>(scratch+0x610,unit(x));memory.store<std::uint8_t>(scratch+0x611,unit(y));
            memory.store<std::uint32_t>(scratch+0x1804,scratch+0x610);memory.store<std::uint32_t>(scratch+0x1808,octagon);
            run(0x0023F3B0);return point(scratch+0x610);
        };
        const Stick none{0,0},full{60,0};
        require(sticks(7900,0)[0]==none && sticks(8300,0)[0]!=none,"original stick response keeps Deluxe's dead zone");
        s.host.gamecube_sticks=true;
        for(int x=-32767;x<=32767;x+=5461) for(int y=-32767;y<=32767;y+=5461) {
            const auto actual=sticks(x,y);
            require(actual[0]==gamecube(x,y,100.8,0x00684078) && actual[1]==gamecube(x,y,91.7,0x00426EA8),
                "GameCube stick response matches a GameCube pad");
        }
        require(sticks(3300,0)[0]==none && sticks(3500,0)[0]!=none,"GameCube stick response has only the GameCube dead zone");
        // Calibrated in the game with Deluxe's response, then switched over.
        constexpr std::int8_t calibrated[]={127,0,82,82,0,127,-82,82,-127,0,-82,-82,0,-127,82,-82};
        for(unsigned i=0;i<16;++i) memory.store<std::uint8_t>(0x00684078+i,static_cast<std::uint8_t>(calibrated[i]));
        const auto reaches=[&] {
            return sticks(32767,0)[0]==full && sticks(-32767,0)[0]==Stick{-60,0} && sticks(0,32767)[0]==Stick{0,60} && sticks(0,-32767)[0]==Stick{0,-60};
        };
        require(reaches(),"GameCube stick response keeps full tilt after a calibration");
        s.host.gamecube_sticks=false;
        require(reaches(),"original stick response keeps full tilt after a calibration");
        s.input=nullptr;
    }
    require(call(301,{0xC000004A})==156,"suspend-count overflow maps to ERROR_SIGNAL_REFUSED");
    constexpr std::string_view name="\\Device\\CdRom0\\default.xbe";
    std::memcpy(memory.access(scratch+0x100,name.size()),name.data(),name.size());
    memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(name.size()));
    memory.store<std::uint16_t>(scratch+0x82,static_cast<std::uint16_t>(name.size()));
    memory.store<std::uint32_t>(scratch+0x84,scratch+0x100);
    memory.store<std::uint32_t>(scratch+0x44,scratch+0x80); // Xbox OBJECT_ATTRIBUTES.ObjectName.
    for(const auto access:std::array<std::uint32_t,3>{GENERIC_WRITE,GENERIC_ALL,FILE_ALL_ACCESS})
        require(call(202,{scratch,access,scratch+0x40,scratch+0x20,1,0})==access_denied,"disc rejects generic and specific write access");
    require(call(202,{scratch,GENERIC_READ,scratch+0x40,scratch+0x20,1,0})==success,"open asynchronous XISO file");
    const auto file=memory.load<std::uint32_t>(scratch),file_object=s.handles.at(file).address;
    require(call(211,{file,scratch+0x20,scratch+0x400,4,8})==success &&
        memory.load<std::uint32_t>(scratch+0x400)==FILE_GENERIC_READ,"disc access query returns mapped generic-read rights");
    require(call(189,{scratch+4,0,0,0})==success,"create completion event");
    const auto event=memory.load<std::uint32_t>(scratch+4),event_object=s.handles.at(event).address;
    require(s.dispatcher_owner(file_object+0x38)==file_object,"file wait retains enclosing FILE_OBJECT");
    // Hold one public reference to inspect completion after closing both handles.
    ++s.object_references[event_object];
    require(call(219,{file,event,0,0,scratch+0x20,scratch+0x200,16,scratch+0x30})==0x103,"queue native read");
    require(s.pending_io_count==1,"read remains pending until native completion is collected");
    require(call(187,{file})==success && call(187,{event})==success,"close handles during read");
    require(s.objects.contains(file_object) && s.object_references.at(file_object)==1 &&
        s.object_references.at(event_object)==2,"pending read retains file and event objects");
    require(call(189,{scratch+8,0,0,0})==success,"allocate another object during read");
    const auto other=memory.load<std::uint32_t>(scratch+8),other_object=s.handles.at(other).address;
    require(other_object!=file_object && other_object!=event_object,"pending object storage cannot be reused");
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
    while(s.pending_io_count && std::chrono::steady_clock::now()<deadline) {s.dispatch_io();if(s.pending_io_count) Sleep(1);}
    require(!s.pending_io_count && memory.load<std::uint32_t>(scratch+0x20)==success &&
        memory.load<std::uint32_t>(scratch+0x24)==16 && memory.load<std::uint32_t>(scratch+0x200)==0x48454258,
        "native read returns original XBE bytes");
    require(!s.objects.contains(file_object) && s.object_references.at(event_object)==1 &&
        memory.load<std::uint32_t>(event_object+4)==1 && memory.load<std::uint32_t>(other_object+4)==0,
        "completion signals its event and releases only its own objects");
    --s.object_references.at(event_object);s.release_object(event_object);
    require(!s.objects.contains(event_object),"event is freed after its final reference");
    require(call(187,{other})==success,"close diagnostic object");
    require(call(202,{scratch,GENERIC_EXECUTE,scratch+0x40,scratch+0x20,1,0x20})==success,"open execute-only disc file");
    const auto execute_file=memory.load<std::uint32_t>(scratch);
    require(call(211,{execute_file,scratch+0x20,scratch+0x400,4,8})==success &&
        memory.load<std::uint32_t>(scratch+0x400)==FILE_GENERIC_EXECUTE,"disc maps generic-execute rights");
    require(call(219,{execute_file,0,0,0,scratch+0x20,scratch+0x200,16,scratch+0x30})==access_denied,"execute access does not grant data reads");
    require(call(187,{execute_file})==success,"close execute-only diagnostic file");
    const std::array<std::array<std::uint32_t,4>,2> sharing_cases{{
        {GENERIC_READ,0,GENERIC_EXECUTE,1},{GENERIC_EXECUTE,1,GENERIC_READ,0}}};
    for(const auto& sharing:sharing_cases) {
        require(call(202,{scratch,sharing[0],scratch+0x40,scratch+0x20,sharing[1],0x20})==success,"open disc sharing owner");
        const auto owner=memory.load<std::uint32_t>(scratch);
        require(memory.load<std::uint8_t>(s.handles.at(owner).address+2)==(2U|(sharing[1]<<4)),
            "data and execution access both publish the shared-read flag");
        require(call(202,{scratch+8,sharing[2],scratch+0x40,scratch+0x20,sharing[3],0x20})==0xC0000043,
            "disc read and execute access honor sharing restrictions in both directions");
        require(call(187,{owner})==success,"close disc sharing owner");
    }
    constexpr std::uint32_t metadata_access=FILE_READ_ATTRIBUTES|SYNCHRONIZE;
    const std::array<std::array<std::uint32_t,4>,2> metadata_cases{{
        {GENERIC_READ,0,metadata_access,7},{metadata_access,0,GENERIC_READ,0}}};
    for(const auto& sharing:metadata_cases) {
        require(call(202,{scratch,sharing[0],scratch+0x40,scratch+0x20,sharing[1],0x20})==success,"open metadata-sharing owner");
        const auto owner=memory.load<std::uint32_t>(scratch);
        require(call(202,{scratch+8,sharing[2],scratch+0x40,scratch+0x20,sharing[3],0x20})==success,
            "metadata-only opens neither acquire nor conflict with data-sharing restrictions");
        const auto other_handle=memory.load<std::uint32_t>(scratch+8),metadata=sharing[0]==metadata_access?owner:other_handle;
        require(memory.load<std::uint8_t>(s.handles.at(metadata).address+2)==0,"metadata-only opens publish no data/share flags");
        require(call(187,{owner})==success && call(187,{other_handle})==success,"close metadata-sharing diagnostic files");
    }
    for(const auto options:{0x20U,0x28U,8U}) {
        require(call(202,{scratch,GENERIC_READ|SYNCHRONIZE,scratch+0x40,scratch+0x20,1,options})==success,"open transfer diagnostic file");
        const auto handle=memory.load<std::uint32_t>(scratch);
        memory.store<std::uint64_t>(scratch+0x30,0);
        require(call(219,{handle,0,0,0,scratch+0x20,scratch+0x1000,16,scratch+0x30})==
            (options&8?invalid_parameter:success),"unbuffered length validation is independent of synchronous mode");
        if(options&0x20) {
            require(memory.load<std::uint32_t>(scratch+0x24)==(options&8?0U:16U),"rejected transfer reports zero bytes");
            require(call(219,{handle,0,0,0,scratch+0x20,scratch+0x1000,2048,scratch+0x30})==success &&
                memory.load<std::uint32_t>(scratch+0x1000)==0x48454258,"aligned synchronous read returns original XBE bytes");
            memory.store<std::uint64_t>(scratch+0x30,1);
            require(call(219,{handle,0,0,0,scratch+0x20,scratch+0x1000,2048,scratch+0x30})==
                (options&8?invalid_parameter:success),"synchronous offset alignment follows the open mode");
            require(call(226,{handle,scratch+0x20,scratch+0x30,8,14})==
                (options&8?invalid_parameter:success),"file-position alignment follows the open mode");
            if(options&8) require(s.handles.at(handle).file->position==2048,"invalid read and seek retain the current position");
        }
        require(call(187,{handle})==success,"close transfer diagnostic file");
    }
    {
        // Mirror the arguments at 308A25 and 308A4F, including the non-null
        // empty search string produced by the original *.* path.
        constexpr std::string_view directory="\\Device\\CdRom0\\";
        std::memcpy(memory.access(scratch+0x100,directory.size()),directory.data(),directory.size());
        memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(directory.size()));
        require(call(202,{scratch,0x100001,scratch+0x40,scratch+0x20,3,0x4021})==success,"open XISO root directory");
        const auto handle=memory.load<std::uint32_t>(scratch);
        memory.store<std::uint16_t>(scratch+0x80,0);
        require(call(207,{handle,0,0,0,scratch+0x20,scratch+0x400,0x148,1,scratch+0x80,0})==success &&
            memory.load<std::uint32_t>(scratch+0x400+60)>0,"XAPI *.* enumerates the disc");
        require(call(187,{handle})==success,"close XISO directory");
    }
    {
        // Subtitle corrections reach guest memory through synchronous reads,
        // uncached and cached asynchronous reads; the cache keeps original bytes.
        constexpr std::string_view script="\\Device\\CdRom0\\media\\dlg\\scn9_e.bin";
        constexpr std::uint32_t script_size=1856;
        const auto buffer=s.allocate(page,page,true,PAGE_READWRITE);
        require(buffer!=0,"allocate subtitle read buffer");
        std::memcpy(memory.access(scratch+0x100,script.size()),script.data(),script.size());
        memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(script.size()));
        memory.store<std::uint16_t>(scratch+0x82,static_cast<std::uint16_t>(script.size()));
        const auto read_script=[&](std::uint32_t options,bool corrected) {
            s.host.corrected_subtitles=corrected;
            require(call(202,{scratch,GENERIC_READ|SYNCHRONIZE,scratch+0x40,scratch+0x20,1,options})==success,"open subtitle script");
            const auto handle=memory.load<std::uint32_t>(scratch);
            memory.store<std::uint64_t>(scratch+0x30,0);
            const auto status=call(219,{handle,0,0,0,scratch+0x20,buffer,script_size,scratch+0x30});
            const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
            while(status==0x103 && s.pending_io_count && std::chrono::steady_clock::now()<deadline) {s.dispatch_io();if(s.pending_io_count) Sleep(1);}
            require((status==success || status==0x103) && memory.load<std::uint32_t>(scratch+0x20)==success &&
                memory.load<std::uint32_t>(scratch+0x24)==script_size,"subtitle script reads completely");
            require(call(187,{handle})==success,"close subtitle script");
            return std::string(static_cast<const char*>(memory.access(buffer,script_size)),script_size);
        };
        const auto corrected=[](const std::string& data) {
            return data.find("forget, AIAI!")!=std::string::npos && data.find("beam onto the planet")!=std::string::npos;
        };
        require(corrected(read_script(0x20,true)),"synchronous script read delivers corrections");
        require(corrected(read_script(0,true)),"uncached asynchronous script read delivers corrections");
        require(corrected(read_script(0,true)),"cached asynchronous script read delivers corrections");
        const auto original=read_script(0,false);
        require(!corrected(original) && original.find("forget AIAI!")!=std::string::npos,"disabled corrections deliver the cached original");
        require(read_script(0x20,false)==original,"disabled synchronous read matches the original");
        s.host.corrected_subtitles=true;
    }
    constexpr std::string_view writable="\\Device\\Harddisk0\\Partition1\\alignment.bin";
    std::memcpy(memory.access(scratch+0x100,writable.size()),writable.data(),writable.size());
    memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(writable.size()));
    memory.store<std::uint16_t>(scratch+0x82,static_cast<std::uint16_t>(writable.size()));
    require(call(190,{scratch,GENERIC_READ|GENERIC_WRITE|SYNCHRONIZE,scratch+0x40,scratch+0x20,0,0,0,2,0x2A})==success,
        "create unbuffered native storage file");
    const auto writable_handle=memory.load<std::uint32_t>(scratch);
    require(file_write_through(s.handles.at(writable_handle).file->native),"synchronous save opened with native write-through");
    const auto metadata=scratch+0x400;
    memory.store<std::uint64_t>(metadata,65536);
    const auto reserve_status=call(226,{writable_handle,scratch+0x20,metadata,8,19});
    require(reserve_status==success || reserve_status==0xC00000BB,"reservation must succeed or report unsupported storage");
    const auto reserved=reserve_status==success?65536U:0U;
    for(unsigned type:{5U,19U,34U}) {
        require(call(211,{writable_handle,scratch+0x20,metadata,52,type})==success &&
            memory.load<std::uint64_t>(metadata+(type==34?32:0))==reserved,"allocation query matches reservation result");
        if(type!=19) require(memory.load<std::uint64_t>(metadata+(type==34?40:8))==0,"reservation preserves EOF");
    }
    constexpr std::uint64_t write_time=132537600000000000ULL,change_time=write_time+40000000;
    memory.fill_elements<std::uint32_t>(metadata,0,9,false);
    memory.store<std::uint64_t>(metadata+16,write_time);memory.store<std::uint64_t>(metadata+24,change_time);
    require(call(226,{writable_handle,scratch+0x20,metadata,36,4})==success,"set distinct write and change timestamps");
    for(unsigned type:{4U,34U}) require(call(211,{writable_handle,scratch+0x20,metadata,52,type})==success &&
        memory.load<std::uint64_t>(metadata+16)==write_time && memory.load<std::uint64_t>(metadata+24)==write_time,
        "both handle queries expose the FATX update time");
    memory.fill_elements<std::uint32_t>(metadata,0,9,false);
    memory.store<std::uint64_t>(metadata+24,change_time);
    require(call(226,{writable_handle,scratch+0x20,metadata,36,4})==success,"FATX ignores a change-time-only request");
    require(call(210,{scratch+0x40,metadata})==success && memory.load<std::uint64_t>(metadata+16)==write_time &&
        memory.load<std::uint64_t>(metadata+24)==write_time && memory.load<std::uint64_t>(metadata+32)==reserved &&
        memory.load<std::uint64_t>(metadata+40)==0,"path and handle report identical timestamps, allocation and EOF");
    if(reserved) for(unsigned reservation:{16384U,0U}) {
        memory.store<std::uint64_t>(metadata,reservation);
        require(call(226,{writable_handle,scratch+0x20,metadata,8,19})==success &&
            call(211,{writable_handle,scratch+0x20,metadata,24,5})==success &&
            memory.load<std::uint64_t>(metadata)==reservation && memory.load<std::uint64_t>(metadata+8)==0,
            "shrinking and releasing a reservation preserves EOF");
    }
    require(call(202,{scratch,FILE_READ_ATTRIBUTES|SYNCHRONIZE,scratch+0x40,scratch+0x20,0,0x20})==success,
        "exclusive data handle allows metadata-only open");
    call(187,{memory.load<std::uint32_t>(scratch)});
    require(call(211,{writable_handle,scratch+0x20,scratch+0x400,4,8})==success &&
        memory.load<std::uint32_t>(scratch+0x400)==(FILE_GENERIC_READ|FILE_GENERIC_WRITE),"native files use mapped read/write rights");
    memory.store<std::uint64_t>(scratch+0x30,0);
    require(call(236,{writable_handle,0,0,0,scratch+0x20,scratch+0x1000,16,scratch+0x30})==invalid_parameter &&
        s.file_size(*s.handles.at(writable_handle).file)==0,"invalid synchronous write leaves the file empty");
    require(call(236,{writable_handle,0,0,0,scratch+0x20,scratch+0x1000,512,scratch+0x30})==success &&
        memory.load<std::uint32_t>(scratch+0x24)==512,"native storage accepts its 512-byte sector size");
    memory.store<std::uint64_t>(scratch+0x30,1);
    require(call(236,{writable_handle,0,0,0,scratch+0x20,scratch+0x1000,512,scratch+0x30})==invalid_parameter &&
        s.file_size(*s.handles.at(writable_handle).file)==512,"invalid write offset leaves the file size intact");
    const auto native_path=s.handles.at(writable_handle).file->host_path;
    require(call(187,{writable_handle})==success,"close native storage diagnostic file");
    require(call(202,{scratch,FILE_READ_ATTRIBUTES|SYNCHRONIZE,scratch+0x40,scratch+0x20,0,0x20})==success,
        "open metadata-only handle first");
    const auto metadata_handle=memory.load<std::uint32_t>(scratch);
    require(call(219,{metadata_handle,0,0,0,scratch+0x20,scratch+0x1000,16,scratch+0x30})==access_denied &&
        call(236,{metadata_handle,0,0,0,scratch+0x20,scratch+0x1000,16,scratch+0x30})==access_denied,
        "metadata handles cannot transfer save data");
    require(call(202,{scratch,FILE_GENERIC_WRITE|DELETE,scratch+0x40,scratch+0x20,0,2})==success,
        "metadata-only open allows exclusive writable open");
    const auto delete_handle=memory.load<std::uint32_t>(scratch);
    require(file_write_through(s.handles.at(delete_handle).file->native),"asynchronous save opened with native write-through");
    for(unsigned mark:{1U,0U}) {
        memory.store<std::uint8_t>(metadata,mark);
        require(call(226,{delete_handle,scratch+0x20,metadata,1,13})==success &&
            call(211,{delete_handle,scratch+0x20,metadata,24,5})==success && memory.load<std::uint8_t>(metadata+20)==mark,
            "standard information follows delete disposition");
    }
    call(187,{delete_handle});call(187,{metadata_handle});
    {
        constexpr std::string_view directory="\\Device\\Harddisk0\\Partition1\\";
        std::memcpy(memory.access(scratch+0x500,directory.size()),directory.data(),directory.size());
        memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(directory.size()));memory.store<std::uint32_t>(scratch+0x84,scratch+0x500);
        require(call(202,{scratch,0x100001,scratch+0x40,scratch+0x20,3,0x4021})==success,"open native storage directory");
        const auto handle=memory.load<std::uint32_t>(scratch);
        constexpr std::string_view pattern="alignment.bin";
        std::memcpy(memory.access(scratch+0x540,pattern.size()),pattern.data(),pattern.size());
        memory.store<std::uint16_t>(scratch+0x90,static_cast<std::uint16_t>(pattern.size()));
        memory.store<std::uint16_t>(scratch+0x92,static_cast<std::uint16_t>(pattern.size()));memory.store<std::uint32_t>(scratch+0x94,scratch+0x540);
        require(call(207,{handle,0,0,0,scratch+0x20,scratch+0x1400,0x148,1,scratch+0x90,0})==success &&
            memory.load<std::uint64_t>(scratch+0x1400+40)==512 && memory.load<std::uint64_t>(scratch+0x1400+8)!=0 &&
            memory.load<std::uint64_t>(scratch+0x1400+24)!=0,"save listing reports size and timestamps");
        call(187,{handle});
        memory.store<std::uint16_t>(scratch+0x80,static_cast<std::uint16_t>(writable.size()));memory.store<std::uint32_t>(scratch+0x84,scratch+0x100);
    }
    const auto reference=CreateFileW(native_path.c_str(),GENERIC_ALL,7,nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
    const auto full_access_status=reference==INVALID_HANDLE_VALUE?file_error(GetLastError()):success;
    if(reference!=INVALID_HANDLE_VALUE) CloseHandle(reference);
    require(call(202,{scratch,GENERIC_ALL,scratch+0x40,scratch+0x20,7,0x20})==full_access_status,
        "full-access native open matches the host's permission result");
    if(full_access_status==success) {
        const auto full_access_file=memory.load<std::uint32_t>(scratch);
        require(call(211,{full_access_file,scratch+0x20,scratch+0x400,4,8})==success &&
            memory.load<std::uint32_t>(scratch+0x400)==FILE_ALL_ACCESS &&
            memory.load<std::uint8_t>(s.handles.at(full_access_file).address+2)==0x7E,
            "native full access reports mapped rights and packed access/share flags");
        require(call(187,{full_access_file})==success,"close full-access native file");
    }
    std::filesystem::path append_path;
    for(const auto options:{0x20U,0U}) {
        require(call(202,{scratch,4U|SYNCHRONIZE,scratch+0x40,scratch+0x20,1,options})==success,"open append-only native file");
        const auto handle=memory.load<std::uint32_t>(scratch);
        auto& append_file=*s.handles.at(handle).file;append_path=append_file.host_path;
        const auto previous_size=s.file_size(append_file);
        memory.store<std::uint64_t>(scratch+0x30,0);
        require(call(236,{handle,0,0,0,scratch+0x20,scratch+0x1000,4,scratch+0x30})==(options?success:0x103),
            "append-only writes ignore a supplied zero offset");
        const auto due=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while(s.pending_io_count && std::chrono::steady_clock::now()<due) {s.dispatch_io();if(s.pending_io_count) Sleep(1);}
        require(!s.pending_io_count && memory.load<std::uint32_t>(scratch+0x20)==success &&
            memory.load<std::uint32_t>(scratch+0x24)==4 && s.file_size(append_file)==previous_size+4,
            "append completion extends the file by exactly its payload");
        if(options) require(call(211,{handle,scratch+0x20,scratch+0x400,8,14})==success &&
            memory.load<std::uint64_t>(scratch+0x400)==previous_size+4 &&
            memory.load<std::uint64_t>(s.handles.at(handle).address+0x14)==previous_size+4,
            "synchronous append publishes its actual ending position");
        require(call(187,{handle})==success,"close append-only diagnostic file");
    }
    File appended(append_path);const auto prefix=appended.read(0,4),suffix=appended.read(512,8);
    require(appended.size()==520 && u32(prefix,0)==0x48454258 && u32(suffix,0)==0x48454258 && u32(suffix,4)==0x48454258,
        "append-only writes preserve the XISO-derived prefix and add both payloads at the end");
    const auto allocation_count=s.allocations.size();
    require(call(167,{UINT32_MAX,PAGE_READWRITE})==0 && call(165,{UINT32_MAX})==0 &&
        call(166,{UINT32_MAX,0,UINT32_MAX,page,PAGE_READWRITE})==0,"oversized native allocations return null");
    memory.store<std::uint32_t>(scratch+0x14,0);memory.store<std::uint32_t>(scratch+0x18,UINT32_MAX);
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE})==no_memory &&
        s.allocations.size()==allocation_count,"oversized virtual allocation returns failure without changing allocations");
    memory.store<std::uint32_t>(scratch+0x18,2*page);
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE})==success,"allocate virtual diagnostic pages");
    const auto virtual_base=memory.load<std::uint32_t>(scratch+0x14);
    memory.store<std::uint32_t>(scratch+0x14,virtual_base|0x80000000U);memory.store<std::uint32_t>(scratch+0x18,0);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_DECOMMIT})==invalid_parameter,"reject an aliased virtual decommit address");
    memory.store<std::uint32_t>(scratch+0x14,virtual_base);memory.store<std::uint32_t>(scratch+0x18,UINT32_MAX);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_DECOMMIT})==invalid_parameter &&
        s.allocations.at(virtual_base).pages==std::vector<std::uint32_t>(2,PAGE_READWRITE),"reject a decommit range before rounding or changing pages");
    memory.store<std::uint32_t>(scratch+0x18,page);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_DECOMMIT})==success &&
        s.allocations.at(virtual_base).pages==std::vector<std::uint32_t>{0,PAGE_READWRITE},"valid decommit affects only its selected page");
    memory.store<std::uint32_t>(scratch+0x18,0);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_RELEASE})==success &&
        s.allocations.size()==allocation_count,"release the virtual diagnostic reservation");
    memory.store<std::uint32_t>(scratch+0x14,0);memory.store<std::uint32_t>(scratch+0x18,static_cast<std::uint32_t>(ram.size()));
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_RESERVE,PAGE_READWRITE})==success,
        "virtual address reservations do not consume physical RAM");
    memory.store<std::uint32_t>(scratch+0x18,0);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_RELEASE})==success,"release uncommitted virtual address space");
    const auto available_before=s.available_memory();
    std::vector<std::uint32_t> fragments;
    while(const auto address=s.allocate(256*1024,page,true,PAGE_READWRITE)) fragments.push_back(address);
    for(unsigned i=0;i<fragments.size();i+=2) s.release_allocation(fragments[i]);
    constexpr std::uint32_t baseball_size=1406976;
    require(s.memory_status().largest_free<baseball_size && s.available_memory()>baseball_size,
        "fragmented physical pool retains enough total memory for the Baseball allocation");
    auto& allocator_cpu=issuer.cpu;allocator_cpu.registers[esp]=scratch+0x800;
    memory.store<std::uint32_t>(scratch+0x800,return_sentinel);
    const std::array virtual_arguments{0U,baseball_size,MEM_COMMIT|memory_nozero,std::uint32_t(PAGE_READWRITE)};
    for(unsigned i=0;i<virtual_arguments.size();++i) memory.store<std::uint32_t>(scratch+0x804+i*4,virtual_arguments[i]);
    invoke_native(allocator_cpu,memory,0x00305F67);
    const auto baseball=allocator_cpu.registers[eax];
    require(baseball && allocator_cpu.eip==return_sentinel && allocator_cpu.registers[esp]==scratch+0x814,
        "original VirtualAlloc satisfies Baseball's request despite physical fragmentation");
    memory.store<std::uint32_t>(baseball,0x12345678);memory.store<std::uint32_t>(baseball+page,0x87654321);
    memory.store<std::uint32_t>(baseball+baseball_size-4,0xABCDEF01);
    require(memory.load<std::uint32_t>(baseball+baseball_size-4)==0xABCDEF01,"entire virtual allocation is readable and writable");
    memory.store<std::uint32_t>(scratch+0x14,baseball);memory.store<std::uint32_t>(scratch+0x18,page);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_DECOMMIT})==success,"decommit virtual backing without releasing its address");
    bool inaccessible=false;try {memory.load<std::uint32_t>(baseball);} catch(const std::runtime_error&) {inaccessible=true;}
    require(inaccessible && memory.load<std::uint32_t>(baseball+page)==0x87654321,"decommit removes only the selected readable mapping");
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_COMMIT,PAGE_READWRITE})==success &&
        memory.load<std::uint32_t>(baseball)==0 && memory.load<std::uint32_t>(baseball+page)==0x87654321 &&
        memory.access(baseball,baseball_size),"recommit zeroes new backing and joins adjacent native spans");
    memory.store<std::uint32_t>(scratch+0x18,0);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_RELEASE})==success,"release Baseball's virtual allocation");
    for(unsigned i=1;i<fragments.size();i+=2) s.release_allocation(fragments[i]);
    require(s.available_memory()==available_before && s.allocations.size()==allocation_count,"fragmentation diagnostic releases all memory");
    memory.store<std::uint32_t>(scratch+0x14,0);memory.store<std::uint32_t>(scratch+0x18,static_cast<std::uint32_t>(ram.size()));
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE})==no_memory &&
        s.allocations.size()==allocation_count,"virtual commitment still respects the 64 MiB physical budget");
    memory.store<std::uint32_t>(scratch+0x14,0x10000000);memory.store<std::uint32_t>(scratch+0x18,3*page);
    require(call(184,{scratch+0x14,0,scratch+0x18,MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE})==success &&
        call(217,{0x10000000,scratch+0x300})==success && memory.load<std::uint32_t>(scratch+0x300)==0x10000000,
        "virtual addresses retain their high bits in allocation and query operations");
    memory.store<std::uint32_t>(0x10000000,0x11223344);memory.store<std::uint32_t>(0x10002000,0x55667788);
    memory.store<std::uint32_t>(scratch+0x14,0x10001000);memory.store<std::uint32_t>(scratch+0x18,page);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_DECOMMIT})==success &&
        call(184,{scratch+0x14,0,scratch+0x18,MEM_COMMIT,PAGE_READWRITE})==success &&
        memory.access(0x10000000,3*page) && memory.load<std::uint32_t>(0x10000000)==0x11223344 &&
        memory.load<std::uint32_t>(0x10001000)==0 && memory.load<std::uint32_t>(0x10002000)==0x55667788,
        "recommit joins both adjacent spans without changing their bytes");
    memory.store<std::uint32_t>(scratch+0x14,0x10000000);memory.store<std::uint32_t>(scratch+0x18,0);
    require(call(199,{scratch+0x14,scratch+0x18,MEM_RELEASE})==success && s.available_memory()==available_before,
        "release of a high virtual address restores committed memory");
    const auto mapped=call(167,{2*page,PAGE_READWRITE});
    require(mapped>=0x80000000U,"allocate mapped system memory");
    for(const auto alias:{0x10000000U,0x70000000U,0xA0000000U,0xC0000000U}) {
        const auto address=(mapped&0x0FFFFFFFU)|alias;
        require(call(217,{address,scratch+0x300})==invalid_parameter &&
            call(180,{address})==0,"unmapped address prefixes cannot identify an allocation");
    }
    for(const auto alias:{0U,0x80000000U,0xF0000000U}) {
        const auto base=(mapped&0x0FFFFFFFU)|alias;
        require(call(217,{base+page,scratch+0x300})==success,"query mapped allocation");
        require(memory.load<std::uint32_t>(scratch+0x300)==base+page && memory.load<std::uint32_t>(scratch+0x304)==base &&
            memory.load<std::uint32_t>(scratch+0x30C)==page && memory.load<std::uint32_t>(scratch+0x314)==PAGE_READWRITE,
            "memory query starts at the requested page and retains its address alias");
    }
    require(call(172,{mapped,2*page})==2,"release mapped diagnostic allocation");
    s.current=nullptr;
    const auto result=std::format("{{\"format\":\"smbd-services-check-v1\",\"passed\":true,\"sha256\":{},\"game_booted\":false,\"audio_device_opened\":false,\"host_full_access_allowed\":{},\"checks\":{}}}",json(image.sha256),full_access_status==success,checks);
    write_text(output/"report.json",result+'\n',false);return result;
}
void Xbox::aspect_ratio(unsigned mode) {
    auto& s=*state_;
    if(!s.current || s.current->cpu.registers[esp]<s.current->stack+64)
        throw std::runtime_error("Change the game aspect ratio at a guest frame boundary");
    auto callback=s.current->cpu;
    callback.preempt=nullptr;callback.diagnostic=nullptr;
    callback.floating.active=false;callback.floating.host_context=nullptr;
    const auto stack=callback.registers[esp]-64;
    configure_widescreen(s.memory,mode);
    s.host.aspect=mode;
    callback.aspect=static_cast<std::uint8_t>(mode);
    for(auto& thread:s.threads) thread->cpu.aspect=callback.aspect;
    s.memory.store<std::uint8_t>(0x6C934C,mode!=0);
    const float width=display_aspects[mode].canvas_width;
    s.memory.store<std::uint32_t>(0x482FC8,std::bit_cast<std::uint32_t>((width+1.0f/16)/8));
    // Verified original leaf routines refresh the canvas and all five camera aspects.
    FloatingScope floating(callback.floating);
    for(const auto entry:{0xADCA0U,0xADD70U}) {
        callback.registers[esp]=stack;callback.eip=0;
        s.memory.store<std::uint32_t>(stack,return_sentinel);
        invoke_native(callback,s.memory,entry);
        if(callback.eip!=return_sentinel || callback.registers[esp]!=stack+4)
            throw NativeBoundary(entry,"aspect refresh has an unexpected ABI");
    }
}
void Xbox::performance_recording(bool enabled) {if(state_->audio) state_->audio->recording(enabled);}
bool Xbox::movie_sync() const {return state_->movie_sync();}
void Xbox::corrected_subtitles(bool enabled) {state_->host.corrected_subtitles=enabled;}
void Xbox::classic_rolling_sound(bool enabled) {state_->host.classic_rolling_sound=enabled;}
void Xbox::gamecube_sticks(bool enabled) {state_->host.gamecube_sticks=enabled;}
// Hooks in E9180. request packs the caller's speed (low byte) and volume.
std::uint32_t rolling_sound_mode(Cpu& cpu,std::uint32_t player) {
    auto* state=Xbox::State::running(cpu);
    return state?state->rolling_mode(player):0;
}
void rolling_sound_layer(Cpu& cpu,std::uint32_t player,std::uint32_t layer,std::uint32_t volume,std::uint32_t request,bool start) {
    auto* state=Xbox::State::running(cpu);
    if(!state) return;
    HostFloatingScope floating(cpu.floating);
    state->rolling_layer(player,layer,volume,request,start);
}
void rolling_sound_stop(Cpu& cpu,std::uint32_t player) {
    auto* state=Xbox::State::running(cpu);
    if(!state) return;
    HostFloatingScope floating(cpu.floating);
    state->rolling_stop(player);
}
// Around the generic background queue at BB4D5..BB4DB. WA2's lamp code D5A20
// draws the WA2_POKO_LIGHT model (claimed through 5788B8) at every
// WA2_POKOPOKO object with depth writes off, then adds glows. The stage also
// places objects named WA2_POKO_LIGHT, which the generic pass queues with
// depth writes on; their alpha-tested sparkles then mask those glows. Queue
// them with depth writes off like the lamp code.
void background_light_depth(Cpu& cpu,Memory& memory,std::uint32_t object,bool begin) {
    auto* state=Xbox::State::running(cpu);
    if(!state) return;
    constexpr std::uint32_t update=0x73CC06; // avdisp z update flag, set by A24C0.
    auto& saved=state->background_light_update;
    if(!begin) {
        if(saved) {memory.store<std::uint8_t>(update,*saved);saved.reset();}
        return;
    }
    constexpr std::string_view light="WA2_POKO_LIGHT";
    const auto name=memory.load<std::uint32_t>(object+4);
    if(!name) return;
    for(std::uint32_t i=0;i<=light.size();++i)
        if(memory.load<std::uint8_t>(name+i)!=(i<light.size()?static_cast<std::uint8_t>(light[i]):0)) return;
    saved=memory.load<std::uint8_t>(update);
    memory.store<std::uint8_t>(update,0);
}
void Xbox::unlimited_render_distance(bool enabled) {
    state_->host.unlimited_render_distance=enabled;
    for(auto& thread:state_->threads) thread->cpu.unlimited_render_distance=enabled;
}
void Xbox::output_gain(float gain) {state_->output_gain=gain;if(state_->audio) state_->audio->output_gain(state_->host.mute_audio?0:gain);}
PerfCounters Xbox::performance_counters() const {
    PerfCounters counters{};const auto& s=*state_;
    if(s.gpu) {
        const auto g=s.gpu->stats();
        counters[unsigned(PerfMetric::draws)]=g.draws;counters[unsigned(PerfMetric::vertices)]=g.vertices;
        counters[unsigned(PerfMetric::submissions)]=g.submissions;counters[unsigned(PerfMetric::packets)]=g.packets;
        counters[unsigned(PerfMetric::methods)]=g.methods;counters[unsigned(PerfMetric::fences)]=g.fences;
        counters[unsigned(PerfMetric::displayed)]=s.host.presented_frames?s.host.presented_frames():0;
        counters[unsigned(PerfMetric::logic_ticks)]=s.simulation_steps;
    }
    if(s.graphics) {
        const auto r=s.graphics->stats();
        counters[unsigned(PerfMetric::buffer_maps)]=r.buffer_maps;counters[unsigned(PerfMetric::buffer_bytes)]=r.total_vertex_bytes;
        counters[unsigned(PerfMetric::texture_uploads)]=r.texture_uploads;counters[unsigned(PerfMetric::texture_bytes)]=r.texture_upload_bytes;
        counters[unsigned(PerfMetric::target_creations)]=r.target_creations;counters[unsigned(PerfMetric::target_copies)]=r.target_copies;
        counters[unsigned(PerfMetric::state_misses)]=r.state_misses;counters[unsigned(PerfMetric::layout_misses)]=r.layout_misses;
        counters[unsigned(PerfMetric::sampler_misses)]=r.sampler_misses;counters[unsigned(PerfMetric::program_creations)]=r.program_creations;
        counters[unsigned(PerfMetric::shader_compiles)]=r.shader_compilations;
    }
    if(s.audio) {
        const auto a=s.audio->stats();counters[unsigned(PerfMetric::audio_batches)]=a.batches;
        counters[unsigned(PerfMetric::audio_mix_ns)]=a.mix_ns;counters[unsigned(PerfMetric::audio_overruns)]=a.overruns;
    }
    return counters;
}
void Xbox::capture_frame(const std::filesystem::path& directory) {
    auto& s=*state_;
    if(!s.gpu) throw std::runtime_error("The game has not initialized graphics yet");
    s.gpu->capture_frame(directory,s.image.sha256,[&s,directory] {
        // Guest execution is paused in the host. Stream the existing RAM
        // without a second 64 MiB allocation or speculative title-specific slices.
        std::ofstream memory_file(directory/"guest-memory.bin",std::ios::binary);
        memory_file.exceptions(std::ios::failbit|std::ios::badbit);
        memory_file.write(reinterpret_cast<const char*>(s.ram.data()),static_cast<std::streamsize>(s.ram.size()));memory_file.close();
        std::ofstream virtual_file(directory/"virtual-memory.bin",std::ios::binary);
        virtual_file.exceptions(std::ios::failbit|std::ios::badbit);virtual_file.write("SMBDVM1\n",8);
        for(const auto& [address,block]:s.allocations) if(block.storage) {
            for(unsigned index=0;index<block.pages.size();) {
                if(!block.pages[index]) {++index;continue;}
                const auto first=index;while(index<block.pages.size() && block.pages[index]) ++index;
                const std::array<std::uint32_t,2> range{address+first*page,(index-first)*page};
                virtual_file.write(reinterpret_cast<const char*>(range.data()),sizeof(range));
                virtual_file.write(reinterpret_cast<const char*>(block.storage.get()+first*page),range[1]);
            }
        }
        constexpr std::array<std::uint32_t,2> end{};virtual_file.write(reinterpret_cast<const char*>(end.data()),sizeof(end));virtual_file.close();
        std::ostringstream output;
        output<<std::format("{{\"format\":\"smbd-game-state-v1\",\"phase\":\"frame_complete\",\"source_sha256\":{},\"frame\":{},\"active_thread\":{},\"gpu_cursor\":{},\"memory\":{{\"base\":0,\"size\":{},\"data\":\"guest-memory.bin\"}},\"recent_io_enabled\":{},\"audio_muted\":{},\"unlimited_render_distance\":{},\"threads\":[",
            json(s.image.sha256),s.gpu->stats().flips,s.current?s.current->id:0,json(hex32(s.gpu_cursor)),s.ram.size(),s.host.trace_io,s.host.mute_audio,s.host.unlimited_render_distance);
        bool first=true;
        for(const auto& thread:s.threads) {
            if(!first) output<<',';first=false;const auto& cpu=thread->cpu;
            output<<std::format("{{\"id\":{},\"routine\":{},\"state\":{},\"suspended\":{},\"wait_object\":{},\"eip\":{},\"flags\":{},\"fs_base\":{},\"stack_base\":{},\"stack_size\":{},\"floating\":{},\"registers\":[",
                thread->id,json(hex32(thread->routine)),json(std::array{"ready","running","waiting","ended"}[unsigned(thread->state)]),
                thread->suspended,json(hex32(thread->wait_object)),json(hex32(cpu.eip)),json(hex32(cpu.flags)),json(hex32(cpu.fs_base)),
                json(hex32(thread->stack)),thread->stack_size,json(hex_bytes(std::as_bytes(std::span(&cpu.floating,1)))));
            for(unsigned i=0;i<cpu.registers.size();++i) {if(i) output<<',';output<<json(hex32(cpu.registers[i]));}
            output<<"]}";
        }
        output<<"],\"allocations\":[";first=true;
        for(const auto& [address,block]:s.allocations) {
            if(!first) output<<',';first=false;
            output<<std::format("{{\"address\":{},\"size\":{},\"protect\":{}}}",json(hex32(address)),block.size,json(hex32(block.protect)));
        }
        output<<"],\"io\":[";first=true;
        for(const auto& io:s.io_trace) {
            if(!first) output<<',';first=false;
            output<<std::format("{{\"ordinal\":{},\"status\":{},\"information\":{},\"callsite\":{},\"path\":{},\"options\":{},\"requested\":{},\"offset\":{},\"buffer\":{}}}",
                io.ordinal,json(hex32(io.status)),io.information,json(hex32(io.callsite)),json(io.path),io.options,io.requested,io.offset,json(hex32(io.buffer)));
        }
        output<<"],\"services\":[";first=true;
        for(unsigned i=0;i<s.service_calls.size();++i) if(s.service_calls[i]) {
            if(!first) output<<',';first=false;output<<std::format("{{\"ordinal\":{},\"calls\":{}}}",i,s.service_calls[i]);
        }
        write_text(directory/"game-state.json",output.str()+"]}\n",false);
    });
    // Include activity from the captured frame itself.
    s.host.trace_io=true;
}
const FrameCaptureStatus& Xbox::capture_status() const {
    static const FrameCaptureStatus empty;
    return state_->gpu?state_->gpu->capture_status():empty;
}
void Xbox::cancel_capture(std::string_view reason) {if(state_->gpu) state_->gpu->cancel_capture(reason);}
BootResult Xbox::run(std::uint32_t budget,std::uint32_t break_address,std::uint32_t break_hit) {
    if(break_address && !break_hit) throw std::runtime_error("A diagnostic breakpoint requires a positive hit count");
    return state_->run(budget,break_address,break_hit);
}
void native_platform(Cpu& cpu,Memory& memory,std::uint32_t address) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(address,"native platform API requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(address,"native platform API received another guest memory");
    HostFloatingScope floating(cpu.floating);
    host.platform(cpu,address);
}
void native_frame_wait(Cpu& cpu,Memory& memory) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"game frame clock requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"game frame clock received another guest memory");
    HostFloatingScope floating(cpu.floating);host.wait_frame(cpu);
}
void native_frame_begin(Cpu& cpu,Memory& memory,std::uint32_t loop) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"game frame clock requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"game frame clock received another guest memory");
    HostFloatingScope floating(cpu.floating);host.begin_frame(loop);
}
void native_stage_time(Cpu& cpu,Memory& memory) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"stage clock requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"stage clock received another guest memory");
    HostFloatingScope floating(cpu.floating);host.sample_stage_time(cpu);
}
void native_stage_group_time(Cpu& cpu,Memory& memory) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"stage group clock requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"stage group clock received another guest memory");
    HostFloatingScope floating(cpu.floating);host.sample_stage_group_time(cpu);
}
void native_menu_layout(Cpu& cpu,Memory& memory,std::uint32_t entry,bool record) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"menu drawing requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"menu drawing received another guest memory");
    host.draw_menu_layout(cpu,entry,record);
}
void native_sample_goals(Cpu& cpu,Memory& memory) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>)
        throw NativeBoundary(cpu.eip,"goal sampling requires the Xbox host provider");
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"goal sampling received another guest memory");
    host.sample_goals(cpu);
}
bool native_goal_query(Cpu& cpu,Memory& memory,std::uint32_t query) {
    if(!cpu.kernel || !cpu.kernel->context || cpu.kernel->entries[255]!=Xbox::State::dispatch_kernel<255>) return false;
    auto& host=*static_cast<Xbox::State*>(cpu.kernel->context);
    if(&host.memory!=&memory) throw NativeBoundary(cpu.eip,"goal query received another guest memory");
    return host.take_goal(cpu,query);
}
}

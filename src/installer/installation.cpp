#include "installation.h"
#include "core/disc.h"
#include "target.h"
#ifdef _WIN32
#include <Windows.h>
#else
#include <sys/stat.h>
#endif
#include <algorithm>
#include <array>
#include <charconv>
#include <fstream>
#include <format>
#include <sstream>

namespace smbd {
namespace {
void replace_file(const std::filesystem::path& temporary,const std::filesystem::path& output) {
#ifdef _WIN32
    if(!MoveFileExW(temporary.c_str(),output.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        const auto error=GetLastError();
        throw std::runtime_error("Cannot save "+path_text(output)+std::format(" (Windows error {}).",error));
    }
#else
    std::filesystem::rename(temporary,output);
#endif
}
struct Temporary {
    std::filesystem::path path;
    explicit Temporary(std::filesystem::path value):path(std::move(value)) {
        if(std::filesystem::exists(path)) throw std::runtime_error("An unfinished installation file already exists: "+path_text(path));
    }
    ~Temporary() {std::error_code error;std::filesystem::remove(path,error);}
};
bool linked(const std::filesystem::path& path) {
    const auto type=std::filesystem::symlink_status(path).type();
#ifdef _WIN32
    if(type==std::filesystem::file_type::junction) return true;
#endif
    return type==std::filesystem::file_type::symlink;
}
std::string install_settings(const std::filesystem::path& settings,const std::filesystem::path& iso,bool copy_disc) {
    const auto disc_path=path_text(copy_disc?std::filesystem::path("data/local/game.iso"):std::filesystem::absolute(iso).lexically_normal());
    if(disc_path.size()>=settings_path_capacity || disc_path.find_first_of("\r\n")!=std::string::npos)
        throw std::runtime_error("The game-image path is too long or contains a line break.");
    std::string preferences="executable=data/local/default.xbe\ndisc="+disc_path+'\n';
    if(std::filesystem::exists(settings)) {
        if(std::filesystem::file_size(settings)>settings_byte_limit) throw std::runtime_error("Existing settings file exceeds 16 KiB.");
        std::ifstream input(settings,std::ios::binary);std::string line;
        while(std::getline(input,line)) {
            if(line.contains('\0')) throw std::runtime_error("Settings contain an embedded zero byte.");
            if(!line.starts_with("executable=") && !line.starts_with("disc=")) preferences+=line+'\n';
        }
        if(input.bad() || !input.eof()) throw std::runtime_error("Cannot read existing settings.");
    }
    if(preferences.size()>settings_byte_limit) throw std::runtime_error("Updated settings would exceed 16 KiB.");
    return preferences;
}
}
void refresh_install_settings(const std::filesystem::path& current,const std::filesystem::path& staged,
                              const std::filesystem::path& iso,bool copy_disc) {
    if(std::filesystem::exists(current)) write_text(staged,install_settings(current,iso,copy_disc),true);
}
bool retained_folder(const std::filesystem::path& root,const std::filesystem::path& child) {
    const auto name=child.filename();
    if((name!="data" && name!="logs" && name!="captures" && name!="build") || linked(child) || !std::filesystem::is_directory(child)) return false;
    return name!="data" || (!std::filesystem::exists(root/"data/local/default.xbe") && !std::filesystem::exists(root/"data/local/game.iso"));
}
void mark_install_staging(const std::filesystem::path& path) {
    write_text(path/staging_marker,install_marker,false);
}
bool install_staging(const std::filesystem::path& path,std::string_view prefix) {
    // A name alone cannot establish that an interrupted setup owns this folder.
    const auto name=path_text(path.filename());
    if(!name.starts_with(prefix) || name.size()==prefix.size() ||
       name.find_first_not_of("0123456789",prefix.size())!=name.npos) return false;
    const auto marker=path/staging_marker;
    if(!std::filesystem::is_regular_file(std::filesystem::symlink_status(marker)) ||
       std::filesystem::file_size(marker)!=install_marker.size()) return false;
    std::ifstream input(marker,std::ios::binary);
    std::string text;
    return std::getline(input,text) && text==install_marker;
}
namespace {
constexpr auto local_image="data/local/game.iso";
std::string image_identity(const std::filesystem::path& path) {
    // Keep the identity of the actual staged file across its rename. Avoid
    // opening the game media for a multi-gigabyte scan on install or removal.
#ifdef _WIN32
    const auto handle=CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE,
        nullptr,OPEN_EXISTING,FILE_FLAG_OPEN_REPARSE_POINT,nullptr);
    if(handle==INVALID_HANDLE_VALUE) return {};
    BY_HANDLE_FILE_INFORMATION info{};
    const bool ok=GetFileInformationByHandle(handle,&info)!=FALSE;
    CloseHandle(handle);
    if(!ok || info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)) return {};
    return std::format("{}-{}-{}-{}-{}-{}-{}",info.dwVolumeSerialNumber,info.nFileIndexHigh,info.nFileIndexLow,
        info.nFileSizeHigh,info.nFileSizeLow,info.ftLastWriteTime.dwHighDateTime,info.ftLastWriteTime.dwLowDateTime);
#else
    struct stat info{};
    if(lstat(path.c_str(),&info) || !S_ISREG(info.st_mode)) return {};
#ifdef __APPLE__
    const auto time=info.st_mtimespec;
#else
    const auto time=info.st_mtim;
#endif
    return std::format("{}-{}-{}-{}-{}",info.st_dev,info.st_ino,info.st_size,time.tv_sec,time.tv_nsec);
#endif
}
}
bool installed_entry(const std::filesystem::path& root,std::string& line) {
    const auto tab=line.find('\t');
    if(utf8_path(line.substr(0,tab))!=local_image) return true;
    // Older manifests list only the path. Keep unverifiable copies.
    if(tab==line.npos || tab+1==line.size() || line.substr(tab+1)!=image_identity(root/local_image)) return false;
    line.resize(tab);return true;
}
void write_install_manifest(const std::filesystem::path& path,const std::set<std::filesystem::path>& files) {
    std::string text(install_marker);text+='\n';
    for(const auto& file:files) {
        text+=path_text(file);
        if(file==local_image) {
            const auto identity=image_identity(path.parent_path()/file);
            if(identity.empty()) throw std::runtime_error("Cannot identify the staged game image.");
            text+='\t';text+=identity;
        }
        text+='\n';
    }
    write_text(path,text,false);
}
bool prepare_disc_copy(const std::filesystem::path& root,const std::filesystem::path& source,bool owned) {
    const auto path=root/local_image;
    if(!std::filesystem::exists(std::filesystem::symlink_status(path)) || owned) return true;
    if(std::filesystem::equivalent(source,path)) return false; // reference the user's existing image
    throw std::runtime_error("Setup cannot replace your existing data/local/game.iso. Keep the selected image in its current location or choose another installation folder.");
}
void finish_install_manifest(const std::filesystem::path& root,const std::filesystem::path& staging,
                             const std::set<std::filesystem::path>& previous,const std::set<std::filesystem::path>& installed) {
    for(const auto& file:previous) if(file!=local_image && !installed.contains(file)) {
        std::filesystem::remove(root/file);
        for(auto parent=file.parent_path();!parent.empty();parent=parent.parent_path()) {
            std::error_code error;
            if(!std::filesystem::remove(root/parent,error)) {
                if(error && error!=std::errc::directory_not_empty) throw std::filesystem::filesystem_error("Cannot remove installation directory",root/parent,error);
                break;
            }
        }
    }
    replace_file(staging/"install-manifest.txt",root/"install-manifest.txt");
}
std::filesystem::path install_relative_path(std::string_view value,bool data) {
    const auto path=utf8_path(value);
    if(path.empty() || !path.has_filename() || path.is_absolute() || path.has_root_name() || path.has_root_directory() ||
       value.find_first_of("\r\n\t:")!=std::string_view::npos || value.contains('\0'))
        throw std::runtime_error("Invalid path in installation manifest.");
    for(const auto& part:path) {
        if(part==".." || part==".") throw std::runtime_error("Invalid installation path.");
#ifdef _WIN32
        if(part.native().ends_with(L'.') || part.native().ends_with(L' ')) throw std::runtime_error("Invalid installation path.");
#endif
    }
    auto first=path_text(*path.begin());
#ifdef _WIN32
    for(auto& c:first) if(c>='A' && c<='Z') c=char(c-'A'+'a');
#endif
    if(first=="logs" || first=="captures" || (first=="data" && !(data && (path=="data/local/default.xbe" || path=="data/local/game.iso"))))
        throw std::runtime_error("The installation manifest includes private user data.");
    return path;
}
std::vector<PayloadEntry> payload_manifest(std::string_view text) {
    if(text.size()>256*1024) throw std::runtime_error("Installation manifest exceeds its size limit.");
    std::istringstream input{std::string(text)};
    std::string line;std::getline(input,line);
    if(line!="SMBD-PAYLOAD-V1") throw std::runtime_error("Invalid installation manifest.");
    std::vector<PayloadEntry> entries;
    while(std::getline(input,line)) {
        const auto a=line.find('\t'),b=line.find('\t',a==std::string::npos?0:a+1);
        if(a==std::string::npos || b==std::string::npos || entries.size()==128) throw std::runtime_error("Invalid payload entry.");
        std::uint64_t size=0;const auto parsed=std::from_chars(line.data()+a+1,line.data()+b,size);
        if(parsed.ec!=std::errc{} || parsed.ptr!=line.data()+b || line.size()-b-1!=64) throw std::runtime_error("Invalid payload size or checksum.");
        entries.push_back({install_relative_path(std::string_view(line).substr(0,a)),size,line.substr(b+1)});
    }
    if(entries.empty()) throw std::runtime_error("Setup does not contain any game files.");
    return entries;
}
std::filesystem::path installed_disc(const std::filesystem::path& root,bool& copy) {
    // The manifest tracks files owned by setup. A retained disc copy may no
    // longer be the image selected in settings.
    const auto settings=root/"data/local/settings.cfg",local=root/"data/local/game.iso";
    std::error_code error;
    if(std::filesystem::file_size(settings,error)<=settings_byte_limit && !error) {
        std::ifstream input(settings);std::string line;
        std::filesystem::path selected;
        while(std::getline(input,line)) if(line.starts_with("disc=")) {
            if(line.back()=='\r') line.pop_back();
            selected=root/utf8_path(line.substr(5));
        }
        if(!selected.empty() && std::filesystem::is_regular_file(selected,error)) {
            copy=copy && std::filesystem::equivalent(selected,local,error);
            return selected;
        }
    }
    return copy && std::filesystem::is_regular_file(local,error)?local:std::filesystem::path{};
}
std::string verify_install_disc(const std::filesystem::path& path,const InstallProgress& progress) {
    if(progress) progress(0,"Checking default.xbe in your game image");
    Disc disc(path);disc.verified_executable();
    if(progress) progress(100,"Game executable verified");
    return std::format("{{\"format\":\"smbd-install-disc-v1\",\"passed\":true,\"verified_file\":\"default.xbe\",\"source_sha256\":{},\"disc_bytes\":{}}}",json(target::sha256),disc.size());
}
std::string install_game_files(const std::filesystem::path& iso,const std::filesystem::path& directory,bool copy_disc,
                              const InstallProgress& progress,const std::atomic_bool* cancel) {
    const auto cancelled=[&] {if(cancel && cancel->load()) throw std::runtime_error("Installation cancelled. Your original game image and saves were kept.");};
    cancelled();
    Disc disc(iso);const auto entry=disc.verified_executable();
    // Links above the selected folder are resolved once; none may appear inside it.
    auto root=std::filesystem::absolute(directory).lexically_normal();
    if(!root.has_filename()) root=root.parent_path();
    if(root!=root.root_path()) root=std::filesystem::weakly_canonical(root.parent_path())/root.filename();
    if(root==root.root_path() || linked(root))
        throw std::runtime_error("Choose an installation folder without links or junctions.");
    const auto local=root/"data/local";
    if(linked(root/"data") || linked(local)) throw std::runtime_error("The game-data folder crosses a link or junction.");
    std::filesystem::create_directories(local);
    const auto executable=local/"default.xbe",settings=local/"settings.cfg",image=local/"game.iso";
    const auto preferences=install_settings(settings,iso,copy_disc);
    if(progress) progress(0,copy_disc?"Copying your game image":"Preparing game files");
    const bool same_image=std::filesystem::exists(image) && std::filesystem::equivalent(iso,image);
    if(copy_disc && !same_image) {
        prepare_disc_copy(root,iso,false);
        if(std::filesystem::space(local).available<disc.size()+entry.size+16*1024*1024)
            throw std::runtime_error("There is not enough free space to copy the game image. Choose another folder or keep the image in its current location.");
        Temporary temporary(local/"game.iso.installing");
        File source(iso);std::ofstream output(temporary.path,std::ios::binary|std::ios::trunc);
        output.exceptions(std::ios::failbit|std::ios::badbit);
        std::vector<std::byte> buffer(1024*1024);unsigned previous=101;
        for(std::uint64_t offset=0;offset<source.size();) {
            cancelled();const auto count=std::min<std::uint64_t>(buffer.size(),source.size()-offset);
            source.read(offset,std::span(buffer).first(static_cast<std::size_t>(count)));
            output.write(reinterpret_cast<const char*>(buffer.data()),static_cast<std::streamsize>(count));offset+=count;
            const auto percent=static_cast<unsigned>(offset*100/source.size());
            if(progress && percent!=previous) {progress(percent,"Copying your game image");previous=percent;}
        }
        output.close();cancelled();
        {Disc copied(temporary.path);copied.verified_executable();}
        replace_file(temporary.path,image);
    }
    cancelled();
    Temporary extracted(local/"default.xbe.installing");disc.extract(entry,extracted.path);
    {File check(extracted.path);if(hash(check,0,check.size())!=target::sha256) throw std::runtime_error("Extracted game executable failed verification.");}
    Temporary configured(local/"settings.cfg.installing");
    write_text(configured.path,preferences,false);
    cancelled();replace_file(extracted.path,executable);replace_file(configured.path,settings);
    if(progress) progress(100,"Game files ready");
    return std::format("{{\"format\":\"smbd-install-files-v1\",\"passed\":true,\"source_sha256\":{},\"copied_disc\":{},\"directory\":{}}}",json(target::sha256),copy_disc,json(path_text(root)));
}
}

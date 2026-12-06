#include "core.hpp"
#include "content.hpp"
#include <set>
#include <algorithm>
#include "storage.hpp"
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <dirent.h>
#include <fstream>
#include <regex>
#include <stdexcept>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#if defined(__PS5__) || defined(__APPLE__)
#include <sys/mount.h>
#ifdef __PS5__
#include <sys/syscall.h>
#endif
#endif
namespace botty {
std::string readText(const fs::path& path, size_t limit) {
  std::ifstream input(path, std::ios::binary);
  if (!input) throw std::runtime_error("Cannot read " + path.string());
  std::string data; char block[4096];
  while (input.read(block, sizeof block) || input.gcount()) {
    data.append(block, size_t(input.gcount()));
    if (data.size() > limit) throw std::runtime_error("File exceeds size limit");
  }
  if (input.bad()) throw std::runtime_error("File read failed");
  return data;
}
void writeJson(const fs::path& path, const json& value) {
  const auto tmp = path.string() + ".tmp";
  int fd = open(tmp.c_str(), O_WRONLY|O_CREAT|O_TRUNC|O_NOFOLLOW, 0600);
  if (fd < 0) throw std::runtime_error("Cannot save job state");
  try {
    const std::string data = value.dump(2) + "\n"; size_t offset = 0;
    while (offset < data.size()) {
      auto n = write(fd, data.data()+offset, data.size()-offset);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) throw std::runtime_error("State write failed");
      offset += size_t(n);
    }
    if (fsync(fd)) throw std::runtime_error("State flush failed");
    close(fd); fd = -1;
    fs::rename(tmp, path);
  } catch (...) { if (fd >= 0) close(fd); throw; }
}
fs::path safeRelative(const std::string& name) {
  if (name.empty() || name.find('\0') != std::string::npos || name.find('\\') != std::string::npos || name.find(':') != std::string::npos)
    throw std::runtime_error("Unsafe archive path");
  fs::path path(name);
  if (path.is_absolute() || path.has_root_name()) throw std::runtime_error("Absolute archive path rejected");
  for (const auto& part : path) if (part == ".." || part == ".") throw std::runtime_error("Archive path traversal rejected");
  return path;
}
fs::path containedExisting(const fs::path& root, const fs::path& path) {
  const auto base = fs::canonical(root); const auto full = fs::canonical(path);
  auto b = base.begin(), f = full.begin();
  for (; b != base.end(); ++b, ++f) if (f == full.end() || *b != *f) throw std::runtime_error("Path leaves the allowed directory");
  if (f == full.end()) throw std::runtime_error("Expected an item inside the directory");
  auto lexicalBase = fs::absolute(root).lexically_normal();
  auto current = lexicalBase;
  auto relative = full.lexically_relative(base);
  // Also reject any symlink in the original lexical path, even if it resolves within root.
  auto original = fs::absolute(path).lexically_normal().lexically_relative(lexicalBase);
  safeRelative(original.string());
  for (const auto& part : original) { current /= part; if (fs::is_symlink(fs::symlink_status(current))) throw std::runtime_error("Symbolic links are not supported"); }
  return full;
}
uint64_t freeBytes(const fs::path& path) {
  struct statvfs data{};
  if (statvfs(path.c_str(), &data)) throw std::runtime_error("Cannot read free disk space");
  return uint64_t(data.f_bavail) * uint64_t(data.f_frsize);
}
namespace {
#ifdef __PS5__
// The payload SDK's *at stubs return a positive kernel errno and leave libc
// errno unchanged. For openat that value even looks like a valid descriptor.
// Read the syscall carry flag and normalize to the POSIX contract we use below.
long relativeFileCall(long number,int fd,const char* path,long argument,long flags=0) {
  register long fourth asm("r10")=flags;
  long result=number;bool failed;
  // PS5's syscall return path also clears caller-saved argument registers.
  // In particular, keeping a live pointer in r8 across fstatat caused an
  // optimized recursive deletion to call a null errno getter afterwards.
  asm volatile("syscall" : "+a"(result), "=@ccc"(failed),
      "+D"(fd), "+S"(path), "+d"(argument), "+r"(fourth)
      : : "rcx","r8","r9","r11","memory");
  if(failed){errno=int(result);return -1;}return result;
}
int openDirectoryAt(int fd,const char* name){return int(relativeFileCall(499,fd,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW));}
int statFileAt(int fd,const char* name,struct stat* info){return int(relativeFileCall(493,fd,name,reinterpret_cast<long>(info),AT_SYMLINK_NOFOLLOW));}
int unlinkFileAt(int fd,const char* name){return int(relativeFileCall(503,fd,name,0));}
int unlinkDirectoryAt(int fd,const char* name){return int(relativeFileCall(503,fd,name,AT_REMOVEDIR));}
#else
int openDirectoryAt(int fd,const char* name){return openat(fd,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW);}
int statFileAt(int fd,const char* name,struct stat* info){return fstatat(fd,name,info,AT_SYMLINK_NOFOLLOW);}
int unlinkFileAt(int fd,const char* name){return unlinkat(fd,name,0);}
int unlinkDirectoryAt(int fd,const char* name){return unlinkat(fd,name,AT_REMOVEDIR);}
#endif
void removeDirectoryAt(int parent,const char* name,dev_t device,uint64_t& done,uint64_t total,const DeleteProgress& progress) {
  const int fd=openDirectoryAt(parent,name);
  if(fd<0){if(errno==ENOENT)return;throw std::runtime_error("Cannot open game folder for deletion");}
  struct stat opened{};
  if(fstat(fd,&opened)||opened.st_dev!=device){close(fd);throw std::runtime_error("Game folder crosses a filesystem boundary");}
  DIR* dir=fdopendir(fd);if(!dir){close(fd);throw std::runtime_error("Cannot enumerate game folder");}
  try {
    while(true){
      errno=0;auto* entry=readdir(dir);
      if(!entry){if(errno)throw std::runtime_error("Cannot read game folder");break;}
      if(!strcmp(entry->d_name,".")||!strcmp(entry->d_name,".."))continue;
      struct stat info{};if(statFileAt(fd,entry->d_name,&info))throw std::runtime_error("Cannot inspect game file");
      if(info.st_dev!=device)throw std::runtime_error("Mounted game files cannot be removed");
      if(S_ISDIR(info.st_mode))removeDirectoryAt(fd,entry->d_name,device,done,total,progress);
      else if(!S_ISREG(info.st_mode))throw std::runtime_error("Game links and special files cannot be removed");
      else {if(unlinkFileAt(fd,entry->d_name))throw std::runtime_error("Cannot remove game file: "+std::string(strerror(errno)));
        ++done;if(progress)progress(done,total,entry->d_name);
      }
    }
    struct stat current{};
    if(statFileAt(parent,name,&current)||current.st_dev!=opened.st_dev||current.st_ino!=opened.st_ino)
      throw std::runtime_error("Game folder changed during deletion");
    if(unlinkDirectoryAt(parent,name))throw std::runtime_error("Cannot remove game folder: "+std::string(strerror(errno)));
    ++done;if(progress)progress(done,total,name);
    closedir(dir);
  }catch(...){closedir(dir);throw;}
}

}
void downloadedFiles(const fs::path& root, const std::vector<fs::path>& files, bool remove,const DeleteProgress& progress) {
  uint64_t done=0;if(remove&&progress)progress(0,files.size(),"");
  for(const auto& file:files) {
    const auto relative=safeRelative(file.string());
    int fd=open(root.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
    if(fd<0)throw std::runtime_error("Cannot open download directory");
    try {
      bool missing=false;
      for(const auto& part:relative.parent_path()) {
        const int next=openDirectoryAt(fd,part.c_str());
        if(next<0) {
          if(errno==ENOENT){missing=true;break;}
          throw std::runtime_error("Cannot access download directory safely");
        }
        close(fd);fd=next;
      }
      if(!missing) {
        const auto name=relative.filename();struct stat info{};
        if(statFileAt(fd,name.c_str(),&info)) {
          if(errno!=ENOENT)throw std::runtime_error("Cannot inspect downloaded file");
        } else {
          if(!S_ISREG(info.st_mode))throw std::runtime_error("Unexpected download entry; deletion refused");
          if(remove) {
            if(unlinkFileAt(fd,name.c_str())&&errno!=ENOENT)throw std::runtime_error("Cannot delete downloaded file; torrent kept paused for retry");
            if(statFileAt(fd,name.c_str(),&info)==0||errno!=ENOENT)
              throw std::runtime_error("Downloaded file still exists; torrent kept paused for retry");
          }
        }
      }
      close(fd);
    } catch(...) {close(fd);throw;}
    ++done;if(remove&&progress)progress(done,files.size(),relative.string());
  }
}
int makeDirectoryRelative(int fd,const char* name,unsigned mode) {
#ifdef __PS5__
  return int(relativeFileCall(SYS_mkdirat,fd,name,mode));
#else
  return mkdirat(fd,name,mode);
#endif
}
int openFileRelative(int fd,const char* name,int flags,unsigned mode) {
#ifdef __PS5__
  return int(relativeFileCall(SYS_openat,fd,name,flags,mode));
#else
  return openat(fd,name,flags,mode);
#endif
}
std::string randomId() {
  unsigned char bytes[16]; arc4random_buf(bytes, sizeof bytes);
  const char* hex = "0123456789abcdef"; std::string out;
  for (auto b : bytes) { out += hex[b >> 4]; out += hex[b & 15]; }
  return out;
}
namespace {
json classifyMembers(const fs::path& root,const std::vector<fs::path>& members,bool keepPackages=false) {
  std::vector<json> candidates;
  std::vector<fs::path> packages;
  for(const auto& relative:members) {
    const auto path=containedExisting(root,root/relative);
    if(!fs::is_regular_file(path))throw std::runtime_error("Content is not a regular file");
    if(path.filename()=="param.json"&&path.parent_path().filename()=="sce_sys") {
      const auto param=json::parse(readText(path,65536));std::string title;
      for(const char* key:{"titleId","title_id","TITLE_ID"})if(param.contains(key)&&param[key].is_string())title=param[key].get<std::string>();
      if(std::regex_match(title,std::regex("PPSA[0-9]{5}"))&&std::find(members.begin(),members.end(),(path.parent_path().parent_path()/"eboot.bin").lexically_relative(root))!=members.end())candidates.push_back({{"kind","folder"},{"source",path.parent_path().parent_path().lexically_relative(root).string()},{"destination",title+"-app"},{"titleId",title}});
    } else {
      const auto ext=asciiLower(path.extension().string());
      if(keepPackages&&(ext==".pkg"||ext==".fpkg"))packages.push_back(relative);
      if(ext!=".exfat"&&ext!=".ffpkg"&&ext!=".ffpfs"&&ext!=".ffpfsc")continue;
      std::ifstream file(path,std::ios::binary);unsigned char h[64]{};file.read(reinterpret_cast<char*>(h),sizeof h);const auto read=file.gcount();
      const auto le=[&](unsigned at,unsigned n){uint64_t value=0;for(unsigned i=0;i<n;++i)value|=uint64_t(h[at+i])<<(8*i);return value;};
      bool recognized=ext==".exfat"&&read>=11&&std::string(reinterpret_cast<char*>(h)+3,8)=="EXFAT   ";
      if((ext==".ffpfs"||ext==".ffpfsc")&&read==64)recognized=(le(0,8)==1||le(0,8)==2)&&le(8,8)==20130315&&le(32,4)>=4096&&le(32,4)<=65536&&(le(32,4)&(le(32,4)-1))==0;
      if(ext==".ffpkg") {file.clear();file.seekg(65536+1372);file.read(reinterpret_cast<char*>(h),4);recognized=file.gcount()==4&&le(0,4)==0x19540119;}
      if(recognized)candidates.push_back({{"kind",ext==".exfat"?"exfat":"image"},{"format",ext.substr(1)},{"source",relative.string()},{"destination",path.filename().string()}});
    }
  }
  if(candidates.empty()&&!packages.empty())
    return {{"kind","unsupported"},{"retainedPackages",true},{"reason","PKG/FPKG files kept for manual installation"}};
  if(candidates.size()!=1)return {{"kind","unsupported"},{"reason",candidates.empty()?"No standalone PS5 folder (param.json + eboot.bin) or supported image found. PKG/FPKG requires conversion on Server.":"Multiple games or images found. Choose one source before preparing."}};
  auto content=std::move(candidates.front());
  const fs::path source=content.at("source").get<std::string>();
  const bool allMovedWithGame=content.at("kind")=="folder"&&std::all_of(packages.begin(),packages.end(),[&](const auto& file){
    if(source.empty()||source==".")return true;
    const auto relative=file.lexically_relative(source);
    return !relative.empty()&&*relative.begin()!="..";
  });
  if(!packages.empty()&&!allMovedWithGame){
    content["retainedPackages"]=true;
    content["reason"]="Move the separate PKG/FPKG files out of the extraction folder before adding the game to Library.";
  }
  return content;
}
}
json classify(const fs::path& root,bool keepPackages) {
  std::vector<fs::path> members;size_t count=0;
  for(const auto& entry:fs::recursive_directory_iterator(root)){
    if(++count>200000)throw std::runtime_error("Too many content entries");
    if(entry.is_symlink()||(!entry.is_directory()&&!entry.is_regular_file()))throw std::runtime_error("Content contains a link or special file");
    if(entry.is_regular_file())members.push_back(entry.path().lexically_relative(root));
  }
  return classifyMembers(root,members,keepPackages);
}
json classifyDownload(const fs::path& root,const json& files,const std::string& marker) {
  std::vector<fs::path> members;std::set<fs::path> expected;
  for(const auto& f:files){
    if(members.size()>=200000)throw std::runtime_error("Too many torrent members");
    const auto relative=safeRelative(f.at("name").get<std::string>());
    const auto path=containedExisting(root,root/relative);
    if(!fs::is_regular_file(path)||fs::file_size(path)!=f.at("length").get<uint64_t>())throw std::runtime_error("Torrent member changed or is incomplete");
    if(!expected.insert(relative).second)throw std::runtime_error("Duplicate torrent member");members.push_back(relative);
  }
  const auto content=classifyMembers(root,members);
  if(content.value("kind","")=="folder"){
    const auto folder=root/fs::path(content.at("source").get<std::string>());
    size_t count=0;for(const auto& e:fs::recursive_directory_iterator(folder)){
      if(++count>200000)throw std::runtime_error("Too many game entries");
      if(e.is_symlink()||(!e.is_directory()&&!e.is_regular_file())||(e.is_regular_file()&&!expected.count(e.path().lexically_relative(root))&&(marker.empty()||e.path()!=folder/marker)))throw std::runtime_error("Game directory contains files outside this torrent");
    }
  }
  return content;
}
// Extraction stays private; only verified content being published becomes readable
// by the game sandbox. Refuse links and special files, and never follow a leaf link.
void prepareLibraryPermissions(const fs::path& source,const std::function<void()>& check) {
  const auto prepare=[&](const fs::path& path) {
    if(check)check();
    int fd=open(path.c_str(),O_RDONLY|O_NOFOLLOW|O_NONBLOCK);
    if(fd<0)throw std::runtime_error("Cannot open library content for permission preparation");
    struct stat info{};
    if(fstat(fd,&info)||(!S_ISDIR(info.st_mode)&&!S_ISREG(info.st_mode))){close(fd);throw std::runtime_error("Unsupported library entry");}
    const auto ext=path.extension().string();
    const bool executable=path.filename()=="eboot.bin"||ext==".elf"||ext==".self"||ext==".prx"||ext==".sprx";
    const mode_t mode=S_ISDIR(info.st_mode)||executable?0755:0644;
    const int result=fchmod(fd,mode);close(fd);
    if(result && errno!=ENOTSUP && errno!=EOPNOTSUPP)throw std::runtime_error("Cannot prepare library permissions; content was not moved");
  };
  if(fs::is_symlink(fs::symlink_status(source)))throw std::runtime_error("Extracted links are not allowed");
  prepare(source);
  if(fs::is_directory(source))for(const auto& entry:fs::recursive_directory_iterator(source)){
    if(entry.is_symlink())throw std::runtime_error("Extracted links are not allowed");
    prepare(entry.path());
  }
}
json movePrepared(const Paths& paths, json job, const Paths* destination, const std::function<void()>& check) {
  const auto& targetPaths=destination?*destination:paths;
  if(check)check();
  if (job.value("status", "") != "ready") throw std::runtime_error("Extraction is not ready to move");
  const std::string id = job.at("id");
  if (!std::regex_match(id,std::regex("[a-f0-9]{32}"))) throw std::runtime_error("Invalid job ID");
  const auto root = containedExisting(paths.extracted, paths.extracted/id);
  const json content = classify(root,job.value("keepPackages",false)); // Never trust a stale client-provided source/destination.
  if (content.value("kind", "") == "unsupported"||content.value("retainedPackages",false)) throw std::runtime_error(content.at("reason"));
  const std::string relative = content.at("source");
  const auto source = relative.empty() || relative == "." ? root : containedExisting(root, root/safeRelative(relative));
  const auto name = safeRelative(content.at("destination").get<std::string>());
  if (name.has_parent_path()) throw std::runtime_error("Invalid library filename");
  fs::create_directories(targetPaths.library);
  if (fs::is_symlink(fs::symlink_status(targetPaths.library))) throw std::runtime_error("Library directory is a symbolic link");
  const auto target = targetPaths.library/name;
  if (fs::exists(fs::symlink_status(target))) throw std::runtime_error("Destination already exists; nothing was replaced");
  prepareLibraryPermissions(source,check);
  // Journal the move before it starts, so a crash is reported as uncertain on restart.
  job["status"]="moving"; job["destination"]=target.string(); writeJson(paths.jobs/(id+".json"),job);
  try {
    struct stat src{},dst{};
    if(stat(source.c_str(),&src)||stat(target.parent_path().c_str(),&dst))throw std::runtime_error("Cannot inspect publication disks");
    if(src.st_dev!=dst.st_dev){
      copyChecked(source,target,check);
      // Publication committed: finish making that destination usable even if a
      // cancellation arrives now. Source cleanup remains cancellable below.
      prepareLibraryPermissions(target);
    }
    else {if(check)check();publishExclusive(source,target);}
  } catch (const std::exception& error) {
    job["status"]="move-error"; job["error"]=error.what(); writeJson(paths.jobs/(id+".json"),job); throw;
  }
  job["status"]="moved"; job["content"]=content; job["libraryStatus"]="pending"; job["phase"]="Close Botty+ and games, then return to the home screen to finish"; writeJson(paths.jobs/(id+".json"),job);
  if(fs::exists(source)){if(check)check();removeTransferred(source);}
  return job;
}
void deleteGameDirectory(const fs::path& root,const fs::path& name,const DeleteProgress& progress) {
  if(safeRelative(name.string()).has_parent_path())throw std::runtime_error("Expected one game directory");
  if(fs::is_symlink(fs::symlink_status(root)))throw std::runtime_error("Library links cannot be deleted");
  const auto target=root/name;
  if(!fs::exists(fs::symlink_status(target)))return; // Retry after external removal or interrupted cleanup.
  const auto full=containedExisting(root,target);
  const auto overlaps=[&](const fs::path& path){
    const auto value=path.lexically_normal().string(),base=full.string();
    return value==base || value.rfind(base+"/",0)==0;
  };
#if defined(__PS5__) || defined(__APPLE__)
  struct statfs* mounts=nullptr;const int count=getmntinfo(&mounts,MNT_NOWAIT);
  if(count<=0)throw std::runtime_error("Cannot verify mounted games; deletion refused");
  for(int i=0;i<count;++i)if(overlaps(mounts[i].f_mntonname)||overlaps(mounts[i].f_mntfromname))
    throw std::runtime_error("Game is mounted. Close and unmount it before deleting its files");
#else
  std::ifstream mounts("/proc/mounts");if(!mounts)throw std::runtime_error("Cannot verify mounted games");
  std::string source,mount,rest;while(mounts>>source>>mount){std::getline(mounts,rest);if(overlaps(source)||overlaps(mount))throw std::runtime_error("Game is mounted; unmount it before deletion");}
#endif
  struct stat base{};if(lstat(root.c_str(),&base))throw std::runtime_error("Cannot inspect library");
  const auto check=[&](const fs::path& path){struct stat st{};
    if(lstat(path.c_str(),&st)||st.st_dev!=base.st_dev||(!S_ISDIR(st.st_mode)&&!S_ISREG(st.st_mode)))
      throw std::runtime_error("Library game contains a mount, link or unsupported file; deletion refused");
  };
  check(full);if(!fs::is_directory(full))throw std::runtime_error("Recorded game folder is not a directory");
  // Validate the complete tree before deleting anything, then use checked descriptor-relative syscalls.
  uint64_t total=1,done=0;
  for(const auto& entry:fs::recursive_directory_iterator(full)){check(entry.path());++total;}
  if(progress)progress(0,total,"");
  const int parent=open(root.c_str(),O_RDONLY|O_DIRECTORY|O_NOFOLLOW);
  if(parent<0)throw std::runtime_error("Cannot open library for deletion");
  try{removeDirectoryAt(parent,name.c_str(),base.st_dev,done,total,progress);close(parent);}catch(...){close(parent);throw;}
  if(fs::exists(fs::symlink_status(target)))throw std::runtime_error("Game files remain; retry deletion");
}

void deleteLibraryGame(const Paths& paths, const json& job,const DeleteProgress& progress) {
  const std::string id=job.at("id"),status=job.value("status","");
  if(!std::regex_match(id,std::regex("[a-f0-9]{32}")) || (status!="moved"&&status!="library-delete-error"))
    throw std::runtime_error("Only a game moved to Library can be deleted");
  const auto content=job.at("content");
  const std::string title=content.value("titleId","");
  if(content.value("kind","")!="folder" || !std::regex_match(title,std::regex("PPSA[0-9]{5}")) || title=="PPSA99071")
    throw std::runtime_error("Only tracked game folders can be deleted; mounted images require manual removal");
  const std::string name=title+"-app";
  if(content.value("destination","")!=name || job.value("destination","")!=(paths.library/name).string())
    throw std::runtime_error("Library destination does not match the recorded game");
  deleteGameDirectory(paths.library,name,progress);
}

}

#include "../../src/Client/ResidentNative.h"
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cstring>
#include <cstdlib>
#include <poll.h>
#include <filesystem>
#include <future>
#include <string>
#include <thread>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

using iiSocietyHelper::ResidentNative;
static std::string readFrame(int fd) {
    unsigned char h[4]; assert(::recv(fd,h,4,MSG_WAITALL)==4);
    const auto n=(unsigned(h[0])<<24)|(unsigned(h[1])<<16)|(unsigned(h[2])<<8)|unsigned(h[3]);
    assert(n>0 && n<1024*1024); std::string body(n,'\0');
    assert(::recv(fd,body.data(),n,MSG_WAITALL)==ssize_t(n)); return body;
}
static void sendFrame(int fd,const std::string &body) {
    const auto n=unsigned(body.size()); const unsigned char h[]{static_cast<unsigned char>(n>>24),static_cast<unsigned char>(n>>16),
        static_cast<unsigned char>(n>>8),static_cast<unsigned char>(n)};
    assert(::send(fd,h,4,0)==4); assert(::send(fd,body.data(),body.size(),0)==ssize_t(body.size()));
}
/// The only process this fixture can launch is this test binary. It has no
/// Society credentials or production paths and accepts one bounded connection.
static int fakeBroker() {
    const auto home=std::filesystem::path(std::getenv("HOME"));
    assert(home.parent_path()==RESIDENT_TEST_DIRECTORY && home.filename().string().starts_with("resident-"));
    const auto root=home/".iisacc-society-ipc-v1";
    assert(::mkdir(root.c_str(),0700)==0);
    const auto path=root/"backend.sock";
    sockaddr_un address{};
    address.sun_family=AF_UNIX;
    assert(path.string().size()<sizeof(address.sun_path));
    std::strcpy(address.sun_path,path.c_str());
    const int server=::socket(AF_UNIX,SOCK_STREAM,0);
    assert(server>=0 && ::bind(server,reinterpret_cast<sockaddr *>(&address),sizeof(address))==0);
    assert(::chmod(path.c_str(),0600)==0 && ::listen(server,1)==0);
    pollfd ready{server,POLLIN,0};
    assert(::poll(&ready,1,6000)>0);
    const int peer=::accept(server,nullptr,nullptr);
    assert(peer>=0);
    sendFrame(peer,"fixture");
    ::close(peer);
    ::close(server);
    return 0;
}

int main(int argc, char **argv) {
    if (argc==2 && std::string_view(argv[1])=="--license-broker") return fakeBroker();
    namespace fs=std::filesystem;
    const auto root=fs::path(RESIDENT_TEST_DIRECTORY)/("resident-"+std::to_string(::getpid()));
    assert(fs::create_directory(root)); ::chmod(root.c_str(),0700);
    const auto path=root/"backend.sock"; const int server=::socket(AF_UNIX,SOCK_STREAM,0); assert(server>=0);
    sockaddr_un address{}; address.sun_family=AF_UNIX; assert(path.string().size()<sizeof(address.sun_path));
    std::strcpy(address.sun_path,path.c_str());
    assert(::bind(server,reinterpret_cast<sockaddr *>(&address),sizeof(address))==0);
    assert(::chmod(path.c_str(),0600)==0); assert(::listen(server,2)==0);
    std::jthread daemon([&] {
        const int client=::accept(server,nullptr,nullptr); assert(client>=0);
        const auto subscribe=readFrame(client); assert(subscribe.find("iisaccsonSubscribe")!=std::string::npos);
        sendFrame(client,R"({"type":"iisaccsonState","resident":{"state":"ready"}})");
        const auto request=readFrame(client);
        assert(request.find("iisaccsonGenerate")!=std::string::npos);
        assert(request.find("hello \\\"app\\\"")!=std::string::npos);
        sendFrame(client,R"({"type":"iisaccsonEvent","event":{"kind":"delta","text":"answer"}})");
        assert(readFrame(client).find("iisaccsonCancel")!=std::string::npos);
        const unsigned char invalid[]{0x7f,0xff,0xff,0xff}; assert(::send(client,invalid,4,0)==4);
        ::close(client);
    });
    ResidentNative client;
    assert(::chmod(path.c_str(),0666)==0); assert(!client.connect(root)); assert(::chmod(path.c_str(),0600)==0);
    assert(client.connect(root)); assert(client.subscribe());
    const auto status=client.receiveJson(); assert(status && status->find("ready")!=std::string::npos);
    const auto request=client.generate({{"user","hello \"app\""}}); assert(request);
    const auto answer=client.receiveJson(); assert(answer && answer->find("answer")!=std::string::npos);
    assert(client.cancel(*request)); assert(!client.receiveJson());
    client.close(); daemon.join();
    std::jthread waitingDaemon([&] {
        const int peer=::accept(server,nullptr,nullptr); assert(peer>=0);
        assert(readFrame(peer).find("iisaccsonSubscribe")!=std::string::npos);
        char byte{}; assert(::recv(peer,&byte,1,0)==0); ::close(peer);
    });
    ResidentNative waiting; assert(waiting.connect(root)); assert(waiting.subscribe());
    std::promise<void> entered; auto enteredFuture=entered.get_future();
    auto read=std::async(std::launch::async,[&] { entered.set_value(); return waiting.receiveJson(); });
    enteredFuture.get(); waiting.close();
    assert(read.wait_for(std::chrono::seconds(2))==std::future_status::ready); assert(!read.get());
    waitingDaemon.join();

    // A partial frame cannot keep a bounded read alive indefinitely. Closing
    // that connection also prevents the tail from becoming a new header.
    std::jthread partialDaemon([&] {
        const int peer=::accept(server,nullptr,nullptr); assert(peer>=0);
        const unsigned char partial[]{0,0,0,5,'{'};
        assert(::send(peer,partial,sizeof(partial),0)==sizeof(partial));
        char byte{}; assert(::recv(peer,&byte,1,0)==0); ::close(peer);
    });
    using namespace std::chrono_literals;
    ResidentNative bounded;
    const auto begin=std::chrono::steady_clock::now();
    const iiSocietyHelper::ResidentWait wait{.deadline=begin+150ms};
    assert(bounded.connect(root,wait));
    const auto timeout=bounded.receiveJson(wait);
    assert(!timeout && timeout.error().find("timed out")!=std::string::npos);
    assert(std::chrono::steady_clock::now()-begin<2s);
    partialDaemon.join();

    // An already retired request must not open a fresh daemon connection.
    const iiSocietyHelper::ResidentWait canceled{.canceled=[] {return true;}};
    assert(!bounded.connect(root,canceled));
    // A broken probe must fail the request without admitting any I/O.
    const iiSocietyHelper::ResidentWait faulty{.canceled=[]() -> bool { throw 17; }};
    try { assert(!bounded.connect(root,faulty)); }
    catch (...) { return 1; }

    // Default signal dispositions must be safe even after the peer has
    // closed. Synchronize with close before submitting the next frame.
    std::jthread departing([&] {
        const int peer=::accept(server,nullptr,nullptr); assert(peer>=0);
        assert(readFrame(peer).find("iisaccsonSubscribe")!=std::string::npos);
        ::close(peer);
    });
    assert(bounded.connect(root)); assert(bounded.subscribe());
    departing.join();
    assert(!bounded.subscribe());
    bounded.close();
    ::close(server);
    // A stale private socket may survive a crash. Only the injected owner
    // removes it. The client must not report success until the peer is live.
    int starts=0;
    int replacement=-1;
    auto start=[&]() -> std::expected<void,std::string> {
        ++starts;
        assert(fs::remove(path));
        replacement=::socket(AF_UNIX,SOCK_STREAM,0);
        assert(::bind(replacement,reinterpret_cast<sockaddr *>(&address),sizeof(address))==0);
        assert(::chmod(path.c_str(),0600)==0 && ::listen(replacement,2)==0);
        return {};
    };
    assert(bounded.connectOnDemand(root,{},start));
    assert(starts==1);
    bounded.close();
    assert(bounded.connectOnDemand(root,{},start));
    bounded.close();
    assert(starts==1);
    ::close(replacement);
    fs::remove(path);
    assert(!bounded.connect(root));
    assert(!bounded.connectOnDemand(root,canceled,start));
    assert(::chmod(root.c_str(),0755)==0);
    assert(!bounded.connectOnDemand(root,{},start));
    assert(::chmod(root.c_str(),0700)==0);
    assert(::symlink("missing",path.c_str())==0);
    assert(!bounded.connectOnDemand(root,{},start));
    fs::remove(path);
    assert(starts==1);
    auto refused=bounded.connectOnDemand(root,{},[]() -> std::expected<void,std::string> {
        return std::unexpected("launch rejected");
    });
    assert(!refused && refused.error()=="launch rejected");
    const auto expiry=std::chrono::steady_clock::now()+90ms;
    auto late=bounded.connectOnDemand(root,{.deadline=expiry},[&]() -> std::expected<void,std::string> {
        ++starts; return {};
    });
    assert(!late && late.error().find("timed out")!=std::string::npos && starts==2);
    assert(std::chrono::steady_clock::now()>=expiry);
    // A caller that did not supply a broker uses the installed-launch path.
    // A bad override must fail closed, without searching the real installation.
#if defined(__APPLE__) || defined(__linux__)
    assert(::setenv("HOME",root.c_str(),1)==0);
    assert(::unsetenv("SOCIETY_LOCAL_BROKER_DIR")==0);
    assert(::setenv("SOCIETY_DAEMON_EXECUTABLE","relative",1)==0);
    auto invalid=bounded.connect();
    assert(!invalid && invalid.error().find("locate")!=std::string::npos);
    assert(::setenv("SOCIETY_DAEMON_EXECUTABLE",fs::canonical(argv[0]).c_str(),1)==0);
    assert(::setenv("SOCIETY_LOCAL_BROKER_DIR",root.c_str(),1)==0);
    assert(!bounded.connect());
    assert(::unsetenv("SOCIETY_LOCAL_BROKER_DIR")==0);
    assert(bounded.connect());
    auto response=bounded.receiveJson({.deadline=std::chrono::steady_clock::now()+2s});
    assert(response && *response=="fixture");
    bounded.close();
    fs::remove(root/".iisacc-society-ipc-v1/backend.sock");
    fs::remove(root/".iisacc-society-ipc-v1");
#endif
    fs::remove(root);
}

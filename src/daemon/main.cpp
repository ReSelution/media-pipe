#include <sdbus-c++/sdbus-c++.h>

#include <cstdio>

// TODO: register org.mpris.MediaPlayer2.amazonmusic and accept the TCP
// connection from the SMTC DLL. Skeleton only: connects to the session bus.
int main()
{
    try {
        auto connection = sdbus::createSessionBusConnection();
        std::printf("connected to session bus as %s\n", connection->getUniqueName().c_str());
    } catch (const sdbus::Error& e) {
        std::fprintf(stderr, "%s: %s\n", e.getName().c_str(), e.getMessage().c_str());
        return 1;
    }
    return 0;
}

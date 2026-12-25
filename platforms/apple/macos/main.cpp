#include <memory>
#include <cstdlib>
#include <cocos2d.h>

#include "environ/cocos2d/AppDelegate.h"
#include "log/TVPInitLog.h"
#include "environ/launch/DesktopLaunch.h"
#include "tjsCommHead.h"
#include "SysInitIntf.h"

USING_NS_CC;

int main(int argc, char *argv[]) {
    TVPLoggingOptions log_options;
    log_options.log_level = TVPExtractLogLevelFromArgv(argc, argv);
    TVPInitLogging(log_options);

    const int launch = krkr::launch::PrepareDesktopLaunch(argc, argv);
    if(launch >= 0)
        return launch;

    static std::unique_ptr<TVPAppDelegate> pAppDelegate =
        std::make_unique<TVPAppDelegate>();

    // From here on the engine may be running, and this host exits through
    // bare exit() calls: AppKit's terminate: on Cmd+Q or logout, the
    // engine's own TVPExitApplication, and the return from main() after the
    // window is closed. atexit handlers run before C++ static destruction,
    // so shut the engine down in one: stop its threads and release the
    // script engine and archives through the at-exit handlers. Leaving that
    // to static destruction aborts on the way out ("mutex lock failed:
    // Invalid argument": the translation-unit statics are destroyed in an
    // unspecified order). TVPSystemUninit is idempotent, so a caller that
    // already ran it is not affected.
    std::atexit(TVPSystemUninit);

    const int result = pAppDelegate->run();
    return krkr::launch::DesktopExitCode() ? krkr::launch::DesktopExitCode()
                                           : result;
}

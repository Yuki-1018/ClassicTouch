// Shared iOS 9-12 lightweight overlay setup (included by both kern/seed.cpp on iOS and
// linux_compat/linux_stubs.cpp on the Linux verification harness so behavior stays identical).
static void seed_ios12_lightweight(const std::string& overlay) {
    if (!profile::ios9plus()) return;
    for (const char* d : {
             "/private",
             "/private/var",
             "/private/var/db",
             "/private/var/db/com.apple.xpc.launchd",
             "/private/var/shm",
             "/private/var/containers",
             "/private/var/containers/Shared",
             "/private/var/containers/Shared/SystemGroup",
             "/private/var/mobile",
             "/private/var/mobile/Library",
             "/private/var/mobile/Library/Preferences",
             "/private/var/mobile/Library/mad",
             "/private/var/mobile/Library/Logs",
             "/private/var/mobile/Library/Logs/MobileContainerManager",
         }) {
        mkdir((overlay + d).c_str(), 0755);
    }
    chmod((overlay + "/private/var/db/com.apple.xpc.launchd").c_str(), 0755);

    // One-time invalidation of stale MobileGestalt cache plists in pre-existing VM containers.
    // Prior builds exposed raw iBoot DeviceTree templates ("syscfg/SwBh/..." where 's'=0x73 set
    // RegionalBehaviorNoWiFi) and bare region-info ("B"), which MobileGestalt persisted into
    // SystemGroup/<UUID>/Library/Caches/com.apple.MobileGestalt.plist. Clearing stale cache files
    // once lets existing containers regenerate clean answers (wi-fi=YES, RegionalBehaviorNoWiFi=NO)
    // so Setup.app does not skip Wi-Fi or crash in DeviceRestoreChoiceController.
    {
        std::string mg_stamp = overlay + "/.ios5s_mg_cache_v1";
        struct stat mst;
        if (stat(mg_stamp.c_str(), &mst) != 0) {
            int removed = 0;
            for (const char* rel : {
                     "/private/var/mobile/Library/Caches/com.apple.MobileGestalt.plist",
                     "/private/var/mobile/Library/Preferences/com.apple.MobileGestalt.plist",
                     "/private/var/containers/Shared/SystemGroup/systemgroup.com.apple.mobilegestaltcache/Library/Caches/com.apple.MobileGestalt.plist",
                 }) {
                if (unlink((overlay + rel).c_str()) == 0) removed++;
            }
            std::string sg_dir = overlay + "/private/var/containers/Shared/SystemGroup";
            if (DIR* d = opendir(sg_dir.c_str())) {
                while (struct dirent* de = readdir(d)) {
                    if (de->d_name[0] == '.') continue;
                    std::string p = sg_dir + "/" + de->d_name + "/Library/Caches/com.apple.MobileGestalt.plist";
                    if (unlink(p.c_str()) == 0) removed++;
                }
                closedir(d);
            }
            if (removed > 0) fprintf(stderr, "[seed] cleared %d stale MobileGestalt.plist cache file(s)\n", removed);
            if (FILE* f = fopen(mg_stamp.c_str(), "wb")) {
                fputs("v1\n", f);
                fclose(f);
            }
        }
    }

    if (!getenv("IOSUSER_IOS12_ALL_DAEMONS")) {
        std::string dp = overlay + "/private/var/db/com.apple.xpc.launchd/disabled.plist";
        bool need_write = true;
        if (FILE* rf = fopen(dp.c_str(), "rb")) {
            char buf[512] = {};
            size_t n = fread(buf, 1, sizeof(buf) - 1, rf);
            fclose(rf);
            if (n > 0 && strstr(buf, "ct-prune-v10") != nullptr) need_write = false;
        }
        if (need_write) {
            static const char* kPruned[] = {
                "com.apple.ABDatabaseDoctor",
                "com.apple.AppleCredentialManagerDaemon",
                "com.apple.AssetCacheLocatorService",
                "com.apple.BTServer.cloudpairing",
                "com.apple.BlueTool",
                "com.apple.CallHistorySyncHelper",
                // com.apple.CommCenter NOT pruned: SpringBoard CoreTelephony
                // CTServerConnection lookup error-spins when disabled (run #283/#286).
                "com.apple.CoreAuthentication.daemon",
                "com.apple.CrashHousekeeping",
                "com.apple.DumpBasebandCrash",
                "com.apple.DumpPanic",
                "com.apple.Maps.mapspushd",
                "com.apple.MobileAccessoryUpdater",
                "com.apple.MobileInternetSharing",
                "com.apple.OTACrashCopier",
                "com.apple.PerfPowerServicesExtended",
                "com.apple.PurpleReverseProxy",
                "com.apple.ReportCrash",
                "com.apple.ReportCrash.SimulateCrash",
                "com.apple.ReportMemoryException",
                "com.apple.VoiceOverTouch",
                "com.apple.WebBookmarks.webbookmarksd",
                "com.apple.WirelessRadioManager",
                "com.apple.adid",
                "com.apple.aggregated",
                "com.apple.ap.adprivacyd",
                "com.apple.cdpd",
                "com.apple.familycircled",
                "com.apple.matd",
                "com.apple.remotemanagementd",
                "com.apple.siriknowledged",
                "com.apple.softwareupdateservicesd",
                "com.apple.watchlistd",
                "com.apple.airtunesd",
                "com.apple.analyticsd",
                "com.apple.ap.adtrackingd",
                "com.apple.appstored",
                "com.apple.apsd",
                "com.apple.askpermissiond",
                "com.apple.aslmanager",
                "com.apple.assetsd",
                "com.apple.assetsd.nebulad",
                "com.apple.assistantd",
                "com.apple.atc",
                "com.apple.atc.atwakeup",
                "com.apple.awdd",
                "com.apple.bird",
                // com.apple.bluetoothd NOT pruned: mediaserverd HAL plugin lookup of
                // com.apple.BTAudioHALPlugin.xpc (MachService of bluetoothd) error-spins
                // 1.3M launchd lookups when the daemon is disabled (run #284 xpc-spin).
                "com.apple.cache_delete",
                "com.apple.calaccessd",
                // com.apple.captiveagent NOT pruned: configd CaptiveNetworkSupport probes
                // captive.apple.com via captiveagent before marking en0 Online / Not Captive.
                "com.apple.carkitd",
                "com.apple.ckkeyrolld",
                "com.apple.cloudd",
                "com.apple.contacts.donation-agent",
                "com.apple.contactsd",
                "com.apple.contextstored",
                "com.apple.coreduetd",
                "com.apple.coreservices.useractivityd",
                "com.apple.coresymbolicationd",
                "com.apple.dasd",
                "com.apple.dataaccess.dataaccessd",
                "com.apple.diagnosticextensionsd",
                // com.apple.dmd NOT pruned: Setup.app Catalyst lookup of com.apple.dmd
                // error-spins on its main thread when disabled (run #314 setup-xpc n=5000+).
                "com.apple.duetexpertd",
                "com.apple.fairplayd.H2",
                "com.apple.familynotification",
                "com.apple.fileprovider.fileproviderd",
                "com.apple.followupd",
                "com.apple.fseventsd",
                "com.apple.ftp-proxy-embedded",
                "com.apple.healthd",
                "com.apple.homed",
                "com.apple.iaptransportd",
                "com.apple.icloud.findmydeviced",
                "com.apple.icloud.fmfd",
                "com.apple.icloud.fmflocatord",
                // com.apple.identityservicesd NOT pruned: IDS lookup clients spin when disabled.
                "com.apple.imagent",
                "com.apple.ind",
                "com.apple.iomfb_bics_daemon",
                "com.apple.itunescloudd",
                "com.apple.itunesstored",
                "com.apple.locationd",
                "com.apple.logd",
                "com.apple.magicswitchd.companion",
                "com.apple.managedconfiguration.mdmd",
                // com.apple.managedconfiguration.profiled NOT pruned: wifid, Setup.app, and lsd
                // spin infinitely looking up com.apple.managedconfiguration.profiled.public
                // (boot16.log: 16 threads xpc-spin, launchd mach-spin n=200001).
                "com.apple.mediaanalysisd",
                "com.apple.medialibraryd",
                "com.apple.mediaremoted",
                "com.apple.mediastream.mstreamd",
                "com.apple.backupd",
                "com.apple.mobile.backupd",
                "com.apple.mobile.cache_delete_app_container_caches",
                "com.apple.mobile.cache_delete_mobile_backup",
                "com.apple.mobile.softwareupdated",
                // com.apple.mobileassetd NOT pruned: mediaserverd MobileAsset XPC
                // crash-loops (Connection invalid) when the daemon is disabled.
                "com.apple.mobilestoredemod",
                "com.apple.mobiletimerd",
                "com.apple.mobilewatchdog",
                "com.apple.mtmergeprops",
                // com.apple.nanoregistryd NOT pruned: SpringBoard main thread sync-XPCs
                // NanoRegistry/NanoPreferencesSync/DND during init and hangs forever
                // (mach -36, run #226) when the daemon is disabled.
                "com.apple.nanoregistrylaunchd",
                "com.apple.nanotimekitcompaniond",
                "com.apple.navd",
                "com.apple.ndoagent",
                "com.apple.nehelper",
                "com.apple.networkserviceproxy",
                "com.apple.newspolicyd",
                "com.apple.parsecd",
                "com.apple.passd",
                "com.apple.photoanalysisd",
                "com.apple.powerd",
                "com.apple.prdaily",
                "com.apple.ptpd",
                "com.apple.quicklook.ThumbnailsAgent",
                "com.apple.rapportd",
                "com.apple.replayd",
                "com.apple.revisiond",
                "com.apple.rolld",
                "com.apple.routined",
                "com.apple.rtcreportingd",
                "com.apple.searchd",
                "com.apple.security.cloudkeychainproxy3",
                "com.apple.seld",
                "com.apple.siri.context.service",
                "com.apple.siriactionsd",
                // com.apple.sharingd NOT pruned: Setup.app -> budd
                // (BYDaemonProximityController -> SFDeviceSetupServiceiOS -> SFService)
                // connects to com.apple.SharingServices; when disabled, Cocoa error 4099
                // causes -[SFService dealloc] -> CoreUtils FatalErrorF("Dealloc without
                // invalidate") BRK #1 crash.
                "com.apple.sosd",
                "com.apple.storebookkeeperd",
                "com.apple.suggestd",
                "com.apple.symptomsd",
                "com.apple.syncdefaultsd",
                "com.apple.sysdiagnose",
                "com.apple.syslogd",
                "com.apple.telephonyutilities.callservicesd",
                "com.apple.timed",
                "com.apple.timezoneupdates.tzd",
                "com.apple.tipsd",
                "com.apple.touchsetupd",
                "com.apple.voiced",
                "com.apple.voicemail.vmd",
                "com.apple.wcd",
                "com.apple.wifiFirmwareLoaderLegacy",
                "com.apple.wifivelocityd",
                "com.apple.wirelessproxd",
            };
            std::string xml =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!-- ct-prune-v10 -->\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n";
            for (const char* label : kPruned) {
                xml += "\t<key>";
                xml += label;
                xml += "</key>\n\t<true/>\n";
            }
            xml += "</dict>\n</plist>\n";
            if (FILE* f = fopen(dp.c_str(), "wb")) {
                fwrite(xml.data(), 1, xml.size(), f);
                fclose(f);
                chmod(dp.c_str(), 0644);
            }
        } else {
            chmod(dp.c_str(), 0644);
        }
        struct stat st;
        // iOS 12 launchd wipes disabled.plist during legacy overrides.plist migration unless disabled.migrated exists!
        std::string dm = overlay + "/private/var/db/com.apple.xpc.launchd/disabled.migrated";
        if (stat(dm.c_str(), &st) != 0) {
            if (FILE* f = fopen(dm.c_str(), "wb")) {
                fclose(f);
                chmod(dm.c_str(), 0644);
            }
        } else {
            chmod(dm.c_str(), 0644);
        }
    }

    // Seed com.apple.migration preferences so datamigrator does not spawn dozens of
    // empty DataClassMigrators (migrationpluginwrapper) when there is no prior
    // user data to migrate. DataMigration.framework -[DMEnvironment lastBuildVersionPref]
    // calls CFPreferencesCopyValue(@"LastSystemVersion", @"com.apple.migration",
    // kCFPreferencesCurrentUser, kCFPreferencesCurrentHost). On iOS 12,
    // CoreFoundation -[_CFXPreferences withSourceForIdentifier:user:byHost:...] zeroes
    // byHost for all non-AnyUser domains, so cfprefsd reads strictly
    // /private/var/mobile/Library/Preferences/com.apple.migration.plist (binary plist).
    // Do NOT seed com.apple.DataMigration.plist (DMContext: forces migration); unlink
    // any stale copy from earlier containers.
    if (profile::ios9plus() && !getenv("IOSUSER_NO_MIG_SEED")) {
        for (const char* stale : {"/private/var/mobile/Library/Preferences/com.apple.DataMigration.plist",
                                  "/private/var/root/Library/Preferences/com.apple.DataMigration.plist"}) {
            unlink((overlay + stale).c_str());
        }
        std::string bld = profile::os().build;
        std::string payload;
#ifdef __APPLE__
        {
            CFStringRef cfBld = CFStringCreateWithCString(nullptr, bld.c_str(), kCFStringEncodingUTF8);
            int32_t zero = 0;
            CFNumberRef cfZero = CFNumberCreate(nullptr, kCFNumberSInt32Type, &zero);
            if (cfBld && cfZero) {
                const void* resKeys[2] = {CFSTR("buildVersion"), CFSTR("success")};
                const void* resVals[2] = {cfBld, kCFBooleanTrue};
                CFDictionaryRef resDict = CFDictionaryCreate(
                    nullptr, resKeys, resVals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                const void* dispKeys[2] = {CFSTR("buildVersion"), CFSTR("disposition")};
                const void* dispVals[2] = {cfBld, cfZero};
                CFDictionaryRef dispDict = CFDictionaryCreate(
                    nullptr, dispKeys, dispVals, 2, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                if (resDict && dispDict) {
                    const void* topKeys[3] = {CFSTR("LastSystemVersion"), CFSTR("DMLastMigrationResults"),
                                              CFSTR("DMUserDataDisposition")};
                    const void* topVals[3] = {cfBld, resDict, dispDict};
                    CFDictionaryRef topDict = CFDictionaryCreate(
                        nullptr, topKeys, topVals, 3, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                    if (topDict) {
                        CFDataRef data = CFPropertyListCreateData(
                            nullptr, topDict, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
                        if (data) {
                            payload.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(data)),
                                           static_cast<size_t>(CFDataGetLength(data)));
                            CFRelease(data);
                        }
                        CFRelease(topDict);
                    }
                }
                if (dispDict) CFRelease(dispDict);
                if (resDict) CFRelease(resDict);
            }
            if (cfZero) CFRelease(cfZero);
            if (cfBld) CFRelease(cfBld);
        }
#endif
        if (payload.empty()) {
            payload =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n"
                "\t<key>LastSystemVersion</key>\n\t<string>" + bld + "</string>\n"
                "\t<key>DMLastMigrationResults</key>\n\t<dict>\n"
                "\t\t<key>buildVersion</key>\n\t\t<string>" + bld + "</string>\n"
                "\t\t<key>success</key>\n\t\t<true/>\n"
                "\t</dict>\n"
                "\t<key>DMUserDataDisposition</key>\n\t<dict>\n"
                "\t\t<key>buildVersion</key>\n\t\t<string>" + bld + "</string>\n"
                "\t\t<key>disposition</key>\n\t\t<integer>0</integer>\n"
                "\t</dict>\n"
                "</dict>\n</plist>\n";
        }
        mkdir((overlay + "/private/var/mobile/Library/UserConfigurationProfiles").c_str(), 0755);
#ifdef __APPLE__
        // Guest files/dirs without com.purplish.attr appear owned by uid 0 (root);
        // cfprefsd, profiled, and mobileactivationd (UserName=mobile) require mobile (501) ownership.
        for (const char* md : {"/private/var/mobile",
                               "/private/var/mobile/Library",
                               "/private/var/mobile/Library/Preferences",
                               "/private/var/mobile/Library/mad",
                               "/private/var/mobile/Library/UserConfigurationProfiles"}) {
            uint32_t da[3] = {501, 501, 0755};
            setxattr((overlay + md).c_str(), "com.purplish.attr", da, sizeof da, 0, XATTR_NOFOLLOW);
        }
#endif
        for (const char* rel : {"/private/var/mobile/Library/Preferences/com.apple.migration.plist",
                                "/private/var/root/Library/Preferences/com.apple.migration.plist"}) {
            std::string mp = overlay + rel;
            bool is_mobile = strncmp(rel, "/private/var/mobile/", 20) == 0;
            std::string dir = mp.substr(0, mp.rfind('/'));
            for (size_t i = 1; i < dir.size(); i++)
                if (dir[i] == '/') mkdir(dir.substr(0, i).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* f = fopen(mp.c_str(), "wb")) {
                fwrite(payload.data(), 1, payload.size(), f);
                fclose(f);
                chmod(mp.c_str(), 0644);
#ifdef __APPLE__
                if (is_mobile) {
                    uint32_t fa[3] = {501, 501, 0644};
                    setxattr(mp.c_str(), "com.purplish.attr", fa, sizeof fa, 0, XATTR_NOFOLLOW);
                }
#else
                (void)is_mobile;
#endif
            }
        }

        // Seed com.apple.accountsd.plist with LastMigrationSystemVersion = bld so
        // Accounts.framework +[ACAccountMigrationLock isMigrationFinished] returns YES.
        // Without this, accountsd (AccountsDaemon.framework) blocks non-migration
        // connections and calls _DMPerformMigration(@"accountsd needs migration to finish")
        // with checkNecessity=NO, bypassing com.apple.migration.plist and forcing all
        // 67 migrationpluginwrapper plugins to run serially.
        std::string accPayload;
#ifdef __APPLE__
        {
            CFStringRef cfBld = CFStringCreateWithCString(nullptr, bld.c_str(), kCFStringEncodingUTF8);
            if (cfBld) {
                const void* k[1] = {CFSTR("LastMigrationSystemVersion")};
                const void* v[1] = {cfBld};
                CFDictionaryRef d = CFDictionaryCreate(
                    nullptr, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
                if (d) {
                    CFDataRef data = CFPropertyListCreateData(
                        nullptr, d, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
                    if (data) {
                        accPayload.assign(reinterpret_cast<const char*>(CFDataGetBytePtr(data)),
                                          static_cast<size_t>(CFDataGetLength(data)));
                        CFRelease(data);
                    }
                    CFRelease(d);
                }
                CFRelease(cfBld);
            }
        }
#endif
        if (accPayload.empty()) {
            accPayload =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n"
                "\t<key>LastMigrationSystemVersion</key>\n\t<string>" + bld + "</string>\n"
                "</dict>\n</plist>\n";
        }
        for (const char* rel : {"/private/var/mobile/Library/Preferences/com.apple.accountsd.plist",
                                "/private/var/root/Library/Preferences/com.apple.accountsd.plist"}) {
            std::string ap = overlay + rel;
            struct stat ast;
            if (stat(ap.c_str(), &ast) == 0) continue;
            bool is_mobile = strncmp(rel, "/private/var/mobile/", 20) == 0;
            if (FILE* f = fopen(ap.c_str(), "wb")) {
                fwrite(accPayload.data(), 1, accPayload.size(), f);
                fclose(f);
                chmod(ap.c_str(), 0644);
#ifdef __APPLE__
                if (is_mobile) {
                    uint32_t fa[3] = {501, 501, 0644};
                    setxattr(ap.c_str(), "com.purplish.attr", fa, sizeof fa, 0, XATTR_NOFOLLOW);
                }
#else
                (void)is_mobile;
#endif
            }
        }
    }

    // Optional setup skip (default OFF so users experience real Setup.app & Activation).
    if (const char* skip = getenv("IOSUSER_SKIP_SETUP"); skip && atoi(skip) != 0) {
        std::string pb = overlay + "/private/var/mobile/Library/Preferences/com.apple.purplebuddy.plist";
        struct stat pbst;
        if (stat(pb.c_str(), &pbst) != 0) {
            std::string xml =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                "<plist version=\"1.0\">\n<dict>\n"
                "\t<key>SetupDone</key>\n\t<true/>\n"
                "\t<key>SetupFinishedAllSteps</key>\n\t<true/>\n"
                "\t<key>SetupState</key>\n\t<string>SetupDone</string>\n"
                "\t<key>SetupVersion</key>\n\t<integer>" + std::to_string(profile::major_version()) + "</integer>\n"
                "\t<key>UserChoseLanguage</key>\n\t<true/>\n"
                "\t<key>SetupLastExit</key>\n\t<string>" + std::string(profile::os().build) + "</string>\n"
                "</dict>\n</plist>\n";
            if (FILE* f = fopen(pb.c_str(), "wb")) {
                fwrite(xml.data(), 1, xml.size(), f);
                fclose(f);
                chmod(pb.c_str(), 0644);
            }
        }
    }
}

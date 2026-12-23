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
             "/private/var/mobile/Library/Logs",
             "/private/var/mobile/Library/Logs/MobileContainerManager",
         }) {
        mkdir((overlay + d).c_str(), 0755);
    }
    chmod((overlay + "/private/var/db/com.apple.xpc.launchd").c_str(), 0755);

    if (!getenv("IOSUSER_IOS12_ALL_DAEMONS")) {
        std::string dp = overlay + "/private/var/db/com.apple.xpc.launchd/disabled.plist";
        struct stat st;
        if (stat(dp.c_str(), &st) != 0) {
            static const char* kPruned[] = {
                "com.apple.AppleCredentialManagerDaemon",
                "com.apple.BTServer.cloudpairing",
                // com.apple.CommCenter NOT pruned: SpringBoard CoreTelephony
                // CTServerConnection lookup error-spins when disabled (run #283/#286).
                "com.apple.CoreAuthentication.daemon",
                "com.apple.CrashHousekeeping",
                "com.apple.DumpPanic",
                "com.apple.MobileAccessoryUpdater",
                "com.apple.MobileInternetSharing",
                "com.apple.OTACrashCopier",
                "com.apple.PerfPowerServicesExtended",
                "com.apple.PurpleReverseProxy",
                "com.apple.ReportCrash",
                "com.apple.ReportCrash.SimulateCrash",
                "com.apple.WirelessRadioManager",
                "com.apple.aggregated",
                "com.apple.airtunesd",
                "com.apple.analyticsd",
                "com.apple.appstored",
                "com.apple.apsd",
                "com.apple.askpermissiond",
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
                "com.apple.cloudd",
                "com.apple.coreduetd",
                "com.apple.dataaccess.dataaccessd",
                // com.apple.dmd NOT pruned: Setup.app Catalyst lookup of com.apple.dmd
                // error-spins on its main thread when disabled (run #314 setup-xpc n=5000+).
                "com.apple.duetexpertd",
                "com.apple.fairplayd.H2",
                "com.apple.familynotification",
                "com.apple.followupd",
                "com.apple.fseventsd",
                "com.apple.ftp-proxy-embedded",
                "com.apple.healthd",
                "com.apple.homed",
                "com.apple.iaptransportd",
                // com.apple.identityservicesd NOT pruned: IDS lookup clients spin when disabled.
                "com.apple.imagent",
                "com.apple.iomfb_bics_daemon",
                "com.apple.itunesstored",
                "com.apple.locationd",
                "com.apple.logd",
                "com.apple.magicswitchd.companion",
                "com.apple.managedconfiguration.mdmd",
                "com.apple.managedconfiguration.profiled",
                "com.apple.mediaanalysisd",
                "com.apple.mediaremoted",
                "com.apple.mediastream.mstreamd",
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
                "com.apple.navd",
                "com.apple.nehelper",
                "com.apple.parsecd",
                "com.apple.photoanalysisd",
                "com.apple.powerd",
                "com.apple.ptpd",
                "com.apple.rapportd",
                "com.apple.revisiond",
                "com.apple.rolld",
                "com.apple.routined",
                "com.apple.security.cloudkeychainproxy3",
                "com.apple.sharingd",
                "com.apple.sosd",
                "com.apple.suggestd",
                "com.apple.symptomsd",
                "com.apple.syslogd",
                "com.apple.timed",
                "com.apple.timezoneupdates.tzd",
                "com.apple.wcd",
                "com.apple.wifiFirmwareLoaderLegacy",
                "com.apple.wifivelocityd",
                "com.apple.wirelessproxd",
            };
            std::string xml =
                "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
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

    // Seed com.apple.migration.plist so datamigrator does not spawn dozens of
    // empty DataClassMigrators (migrationpluginwrapper) when there is no prior
    // user data to migrate. Both the mobile and root preference domains are
    // consulted (16H88 DataMigration), and an existing container's stale plist
    // (older build / Unactivated era) is repaired by overwriting every boot:
    // LastSystemVersion must equal the current build or migration reruns.
    // LaunchServices still populates the full app DB via lsd -> installd, and
    // Setup.app still runs normally.
    if (profile::ios9plus() && !getenv("IOSUSER_NO_MIG_SEED")) {
        std::string bld = profile::os().build;
        std::string xml =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
            "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n"
            "\t<key>LastSystemVersion</key>\n\t<string>" + bld + "</string>\n"
            "\t<key>lastBuildVersionPref</key>\n\t<string>" + bld + "</string>\n"
            "\t<key>lastMigrationResultsPref</key>\n\t<dict>\n"
            "\t\t<key>dmlmr_success</key>\n\t\t<true/>\n"
            "\t\t<key>dmlmr_buildVersion</key>\n\t\t<string>" + bld + "</string>\n"
            "\t</dict>\n"
            "\t<key>DMLastMigrationResults</key>\n\t<dict>\n"
            "\t\t<key>buildVersion</key>\n\t\t<string>" + bld + "</string>\n"
            "\t\t<key>success</key>\n\t\t<true/>\n"
            "\t</dict>\n"
            "</dict>\n</plist>\n";
        for (const char* rel : {"/private/var/mobile/Library/Preferences/com.apple.migration.plist",
                                "/private/var/root/Library/Preferences/com.apple.migration.plist",
                                "/private/var/mobile/Library/Preferences/com.apple.DataMigration.plist",
                                "/private/var/root/Library/Preferences/com.apple.DataMigration.plist",
                                "/private/var/mobile/Library/Preferences/ByHost/com.apple.migration.00000000-0000-1000-8000-000000000001.plist",
                                "/private/var/root/Library/Preferences/ByHost/com.apple.migration.00000000-0000-1000-8000-000000000001.plist"}) {
            std::string mp = overlay + rel;
            // Ensure the Preferences directory exists in the overlay.
            std::string dir = mp.substr(0, mp.rfind('/'));
            for (size_t i = 1; i < dir.size(); i++)
                if (dir[i] == '/') mkdir(dir.substr(0, i).c_str(), 0755);
            mkdir(dir.c_str(), 0755);
            if (FILE* f = fopen(mp.c_str(), "wb")) {
                fwrite(xml.data(), 1, xml.size(), f);
                fclose(f);
                chmod(mp.c_str(), 0644);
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

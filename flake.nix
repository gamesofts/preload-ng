{
  description = "Preload-NG - Adaptive readahead daemon for Linux";

  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    flake-utils.url = "github:numtide/flake-utils";
  };

  outputs =
    {
      self,
      nixpkgs,
      flake-utils,
    }:
    flake-utils.lib.eachDefaultSystem (
      system:
      let
        pkgs = nixpkgs.legacyPackages.${system};

        preload-ng-bin = pkgs.stdenv.mkDerivation rec {
          pname = "preload-ng";
          version = "2.0.0";

          src = ./bin;

          # No build required - using precompiled binary
          dontBuild = true;
          dontConfigure = true;

          nativeBuildInputs = with pkgs; [ autoPatchelfHook ];
          buildInputs = with pkgs; [ glib ];

          installPhase = ''
            runHook preInstall

            # Install binary
            install -Dm755 preload $out/bin/preload

            # Install config
            install -Dm644 preload.conf $out/etc/conf.d/preload.conf

            runHook postInstall
          '';

          meta = with pkgs.lib; {
            description = "Makes applications run faster by prefetching binaries and shared objects";
            homepage = "https://github.com/gamesofts/preload-ng";
            license = licenses.gpl2Only;
            platforms = platforms.linux;
            mainProgram = "preload";
            maintainers = [ ];
          };
        };

        preload-ng-src = pkgs.stdenv.mkDerivation rec {
          pname = "preload-ng";
          version = "2.0.0";

          src = ./preload-src;

          nativeBuildInputs = with pkgs; [
            pkg-config
          ];
          buildInputs = with pkgs; [ glib ];

          installPhase = ''
            runHook preInstall

            # Install binary
            install -Dm755 preload $out/bin/preload

            # Install config
            install -Dm644 preload.conf $out/etc/conf.d/preload.conf

            runHook postInstall
          '';

          meta = with pkgs.lib; {
            description = "Adaptive HDD & Spare-RAM readahead daemon for Linux";
            homepage = "https://github.com/gamesofts/preload-ng";
            license = licenses.gpl2Only;
            platforms = platforms.linux;
            mainProgram = "preload";
            maintainers = [ ];
          };
        };
      in
      {
        packages = {
          default = preload-ng-src;
          inherit preload-ng-bin preload-ng-src;
        };

        # Development shell with build dependencies
        devShells.default = pkgs.mkShell {
          inputsFrom = [ preload-ng-src ];
          packages = with pkgs; [
            gdb
            valgrind
          ];
        };
      }
    )
    // {
      # NixOS module
      nixosModules.default =
        {
          config,
          lib,
          pkgs,
          ...
        }:
        let
          cfg = config.services.preload-ng;
          preload-pkg =
            if cfg.usePrecompiled then
              self.packages.${pkgs.stdenv.hostPlatform.system}.preload-ng-bin
            else
              self.packages.${pkgs.stdenv.hostPlatform.system}.preload-ng-src;

          # Generate preload.conf content from options
          configContent = ''
            [model]

            cycle = ${toString cfg.settings.cycle}
            usecorrelation = ${lib.boolToString cfg.settings.useCorrelation}
            minsize = ${toString cfg.settings.minSize}
            memtotal = ${toString cfg.settings.memTotal}
            memfree = ${toString cfg.settings.memFree}
            memcached = ${toString cfg.settings.memCached}
            membuffers = ${toString cfg.settings.memBuffers}
            memreserve = ${toString cfg.settings.memReserve}
            maxcachepct = ${toString cfg.settings.maxCachePct}
            halflifedays = ${toString cfg.settings.halfLifeDays}

            [system]

            doscan = ${lib.boolToString cfg.settings.doScan}
            dopredict = ${lib.boolToString cfg.settings.doPredict}
            autosave = ${toString cfg.settings.autoSave}
            mapprefix = ${cfg.settings.mapPrefix}
            exeprefix = ${cfg.settings.exePrefix}
            prediction_algorithm = ${cfg.settings.predictionAlgorithm}
            maxprocs = ${toString cfg.settings.processes}
            sortstrategy = ${toString cfg.settings.sortStrategy}
            iobudget = ${toString cfg.settings.ioBudget}
            iobusypct = ${toString cfg.settings.ioBusyPct}
            trackopenfiles = ${lib.boolToString cfg.settings.trackOpenFiles}
            usenetlink = ${lib.boolToString cfg.settings.useNetlink}
            pauseonbattery = ${lib.boolToString cfg.settings.pauseOnBattery}
          '';

          # Create a wrapped package with the custom config in the same store path
          configuredPackage = pkgs.symlinkJoin {
            name = "preload-ng-configured-${cfg.package.version}";
            paths = [ cfg.package ];
            postBuild = ''
                # Remove the default config symlink and replace with custom one
                rm -rf $out/etc
                mkdir -p $out/etc/conf.d
                cat > $out/etc/conf.d/preload.conf << 'EOF'
              ${configContent}
              EOF
            '';
          };
        in
        {
          options.services.preload-ng = {
            enable = lib.mkEnableOption "preload-ng daemon";

            usePrecompiled = lib.mkOption {
              type = lib.types.bool;
              default = false;
              description = "Whether to use the precompiled binary (true) or compile from source (false).";
            };

            debug = lib.mkOption {
              type = lib.types.bool;
              default = false;
              description = "Enable debug mode. Outputs verbose debug messages.";
            };

            package = lib.mkOption {
              type = lib.types.package;
              default = preload-pkg;
              description = "The preload package to use.";
            };

            settings = {
              cycle = lib.mkOption {
                type = lib.types.int;
                default = 10;
                description = "Quantum of time for preload in seconds. Use an even number.";
              };

              useCorrelation = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Whether to use correlation coefficient in legacy Markov mode.";
              };

              minSize = lib.mkOption {
                type = lib.types.int;
                default = 524288;
                description = "Minimum sum of the length of maps (in bytes) for preload to track.";
              };

              memTotal = lib.mkOption {
                type = lib.types.int;
                default = -15;
                description = "Percentage of total memory to add/reserve (-100 to 100).";
              };

              memFree = lib.mkOption {
                type = lib.types.int;
                default = 80;
                description = "Percentage of MemAvailable allowed for warm page cache (-100 to 100).";
              };

              memCached = lib.mkOption {
                type = lib.types.int;
                default = 0;
                description = "Legacy percentage of cached memory (-100 to 100).";
              };

              memBuffers = lib.mkOption {
                type = lib.types.int;
                default = 0;
                description = "Legacy percentage of buffer memory (-100 to 100).";
              };

              memReserve = lib.mkOption {
                type = lib.types.int;
                default = 256;
                description = "Hard minimum available RAM headroom to reserve (MB).";
              };

              maxCachePct = lib.mkOption {
                type = lib.types.int;
                default = 75;
                description = "Maximum percentage of total RAM preload may aim to keep warm.";
              };

              halfLifeDays = lib.mkOption {
                type = lib.types.int;
                default = 14;
                description = "Exponential aging half-life in days of active runtime.";
              };

              doScan = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Whether preload should monitor running processes.";
              };

              doPredict = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Whether preload should make predictions and prefetch.";
              };

              autoSave = lib.mkOption {
                type = lib.types.int;
                default = 1800;
                description = "Auto-save period in seconds.";
              };

              mapPrefix = lib.mkOption {
                type = lib.types.str;
                default = "/nix/store/;/run/current-system/;/home/;!/";
                description = "Path prefixes for mapped/opened files.";
              };

              exePrefix = lib.mkOption {
                type = lib.types.str;
                default = "/nix/store/;/run/current-system/;/home/;!/";
                description = "Path prefixes for executables.";
              };

              predictionAlgorithm = lib.mkOption {
                type = lib.types.enum [
                  "Adaptive"
                  "VOMM"
                  "Markov"
                ];
                default = "Adaptive";
                description = ''
                  Prediction algorithm:
                  "Adaptive" = Multi-expert online Hedge ensemble (Recommended)
                  "VOMM"     = Standalone bounded Suffix-Tree PPM-C
                  "Markov"   = Legacy pairwise Markov chain
                '';
              };

              processes = lib.mkOption {
                type = lib.types.int;
                default = 0;
                description = "Parallel readahead workers (0 = auto: 1 sequential on HDD).";
              };

              sortStrategy = lib.mkOption {
                type = lib.types.enum [
                  0
                  1
                  2
                  3
                ];
                default = 3;
                description = "I/O sorting strategy: 0=none, 1=path, 2=inode, 3=block (FIEMAP).";
              };

              ioBudget = lib.mkOption {
                type = lib.types.int;
                default = 32;
                description = "Maximum MB of cold disk reads per cycle.";
              };

              ioBusyPct = lib.mkOption {
                type = lib.types.int;
                default = 25;
                description = "Disk busy utilization % threshold above which preload yields.";
              };

              trackOpenFiles = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Discover read-only regular asset files via /proc/<pid>/fd.";
              };

              useNetlink = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Use Linux CN_IDX_PROC netlink exec events when permitted.";
              };

              pauseOnBattery = lib.mkOption {
                type = lib.types.bool;
                default = true;
                description = "Pause background disk prefetch when running on battery power.";
              };

            };
          };

          config = lib.mkIf cfg.enable {
            systemd.services.preload-ng = {
              description = "Preload-NG Daemon";
              wantedBy = [ "basic.target" ];
              after = [ "local-fs.target" ];
              before = [ "systemd-user-sessions.service" ];

              serviceConfig = {
                Type = "simple";
                ExecStart = "${configuredPackage}/bin/preload --foreground --conffile ${configuredPackage}/etc/conf.d/preload.conf --statefile /var/lib/preload/preload.state ${
                  if cfg.debug then "-d" else "--logfile ''"
                }";
                Restart = "on-failure";

                # Hardening
                ProtectSystem = "strict";
                ProtectHome = true;
                PrivateTmp = true;
                NoNewPrivileges = true;

                # Automatically create /var/lib/preload
                StateDirectory = "preload";

                ReadWritePaths = [
                  "/var/log"
                ];
              };

              preStart = ''
                # /var/lib/preload is created by StateDirectory
                mkdir -p /var/log
              '';
            };

            environment.systemPackages = [ cfg.package ];
          };
        };

      # Overlay for use in other flakes
      overlays.default = final: prev: {
        preload-ng = self.packages.${prev.stdenv.hostPlatform.system}.default;
        preload-ng-bin = self.packages.${prev.stdenv.hostPlatform.system}.preload-ng-bin;
        preload-ng-src = self.packages.${prev.stdenv.hostPlatform.system}.preload-ng-src;
      };
    };
}

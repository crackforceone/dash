#!/bin/bash

#repo addresses
aasdkRepo="https://github.com/crackforceone/aasdk"
openautoRepo="https://github.com/crackforceone/openauto"
pulseaudioRepo="https://gitlab.freedesktop.org/pulseaudio/pulseaudio.git"

#Help text
display_help() {
    echo
    echo "   --deps           install all dependencies"
    echo "   --aasdk          install and build aasdk"
    echo "   --openauto       install and build openauto "
    echo "   --dash           install and build dash "
    echo "   --pulseaudio     build PulseAudio 17.0 into /opt/pulseaudio-17 (wideband mSBC calls via oFono)"
    echo "   --bluez          install and build bluez to fix raspberry pi bluetooth outbound connection"
    echo "   --ofono          install and configure ofono to allow bluetooth HFP"
    echo "   --debug          create a debug build "
    echo
}

# Check Distro version
if [ -f /etc/os-release ]; then
  OS_DISTRO=$(source /etc/os-release; echo ${PRETTY_NAME%% *})
  if [ $OS_DISTRO = "Debian" ]; then
    isDebian=true
    #determine if script is being run on bullseye or above
    read -d . DEBIAN_VERSION < /etc/debian_version
    if (( $DEBIAN_VERSION > 10 )); then
      echo Detected Debian version of Bullseye or above
      BULLSEYE=true
    else
      echo Older version of Debian detected
      BULLSEYE=false
    fi
  elif [ $OS_DISTRO = "Ubuntu" ]; then
    isUbuntu=true
    UBUNTU_VERSION=$(source /etc/os-release; echo ${VERSION_ID%% *} | cut -c1-2)
    if (( $UBUNTU_VERSION >= 22 )); then
      echo Detcted Ubuntu version of Jammy or above
      JAMMY=true
    else
      echo Older version of Ubuntu detected.
      JAMMY=false
    fi
  else
    echo "Unsupported OS detected. Recommended Debian 12 or Ubuntu 22.04"
    exit 1
  fi
fi

#check if /etc/rpi-issue exists, if not set the install Args to be false
if [ -f /etc/rpi-issue ]
then
  rpiModel=$(awk '{print $3}' < /sys/firmware/devicetree/base/model)
  echo "Detected Raspberry Pi Model $rpiModel"
  installArgs="-DRPI_BUILD=true"
  isRpi=true
else
  installArgs=""
  isRpi=false
fi

#check for potential resource limit
totalMem=$(free -tm | awk '/Total/ {print $2}')
if [[ $totalMem -lt 1900 ]]; then
  echo "$totalMem MB RAM detected"
  echo "You may run out of memory while compiling with less than 2GB"
  echo "Consider raising swap space or compiling on another machine"
  sleep 5;
fi

BUILD_TYPE="Release"

#check to see if there are any arguments supplied, if none are supplied run full install
if [ $# -gt 0 ]; then
  #initialize all arguments to false before looping to find which are available
  deps=false
  aasdk=false
  openauto=false
  dash=false
  pulseaudio=false
  bluez=false
  ofono=false
    while [ "$1" != "" ]; do
        case $1 in
            --deps )           deps=true
                                    ;;
            --aasdk )           aasdk=true
                                    ;;
            --openauto )       openauto=true
                                    ;;
            --dash )           dash=true
                                    ;;
            --pulseaudio )     pulseaudio=true
                                    ;;
            --bluez )          bluez=true
                                    ;;
            --ofono )          ofono=true
                                    ;;
            --debug )          BUILD_TYPE="Debug"
                                    ;;
            -h | --help )           display_help
                                    exit
                                    ;;
            * )                     display_help
                                    exit 1
        esac
        shift
    done
else
    echo -e Full install running'\n'
    deps=true
    aasdk=true
    openauto=true
    dash=true
    pulseaudio=false
    bluez=false
    ofono=false
    if [ $isRpi = true ]; then
      pulseaudio=true
      bluez=true
      ofono=false # Skip Ofono due to issue with Bluetooth HSP
    fi
fi

script_path=$(dirname "$(realpath -s "$0")")
echo "Script directory is $script_path"

installArgs="-DCMAKE_BUILD_TYPE=${BUILD_TYPE} $installArgs"

#Array of dependencies any new dependencies can be added here
dependencies=(
"alsa-utils"
"cmake"
"${BOOST_DEV_PKG:-libboost-all-dev}"   # Ubuntu 26.04: libboost1.83-all-dev (1.87+ removed io_service, 1.89 boost_system)
"libusb-1.0-0-dev"
"libssl-dev"
"libprotobuf-dev"
"protobuf-c-compiler"
"protobuf-compiler"
"libqt5multimedia5"
"libqt5multimedia5-plugins"
"libqt5multimediawidgets5"
"qtmultimedia5-dev"
"libqt5bluetooth5"
"libqt5bluetooth5-bin"
"qtconnectivity5-dev"
"pulseaudio"
"pulseaudio-module-bluetooth"
"librtaudio-dev"
"libkf5bluezqt-dev"
"libtag1-dev"
"qml-module-qtquick2"
"libglib2.0-dev"
"libgstreamer1.0-dev"
"gstreamer1.0-plugins-base-apps"
"gstreamer1.0-plugins-bad"
"gstreamer1.0-libav"
"gstreamer1.0-alsa"
"libgstreamer-plugins-base1.0-dev"
"qtdeclarative5-dev"
"libgstreamer-plugins-bad1.0-dev"
"libdrm-dev"
"libevdev-dev"         # gamepad input for the SNES emulator (AA split view)
"libretro-snes9x"      # SNES core loaded by dash in the AA split view
"libunwind-dev"
"qml-module-qtmultimedia"
"libqt5serialbus5-dev"
"libqt5serialbus5-plugins"
"libqt5serialport5-dev"
"libqt5websockets5-dev"
"libqt5svg5-dev"
"build-essential"
"libtool"
"autoconf"
"ffmpeg"
)


###############################  dependencies  #########################
if [ $deps = false ]
  then
    echo -e skipping dependencies '\n'
  else
    if [ $isDebian ] && [ $BULLSEYE = false ]; then
      echo Adding qt5-default to dependencies
      dependencies[${#dependencies[@]}]="qt5-default"
    fi

    echo installing dependencies
    #loop through dependencies and install
    echo Running apt-get update
    sudo apt-get update

    installString="sudo apt-get install -y "

    #create apt-get install string
    for i in ${dependencies[@]}; do
      installString+=" $i"
    done

    #run install
    ${installString}
    if [[ $? -eq 0 ]]; then
        echo -e All dependencies Installed ok '\n'
    else
        echo Package failed to install with error code $?, quitting check logs above
        exit 1
    fi
fi

############################### pulseaudio #########################
if [ $pulseaudio = false ]
  then
    echo -e skipping pulseaudio '\n'
  else
    # PulseAudio 17.0 supports wideband (mSBC, 16 kHz) Bluetooth calls through oFono.
    # Do not use 16.x: its module-combine-sink aborts PulseAudio (fixed in 16.99.1/17.0).
    # It is installed into its own prefix so the distribution's pulseaudio.service and udev
    # rules are not overwritten. A systemd user drop-in (pa17.conf) switches to it.
    paVersion="v17.0"
    paPrefix="/opt/pulseaudio-17"
    paLibDir="$paPrefix/lib/$(dpkg-architecture -qDEB_HOST_MULTIARCH)"

    #change to project root
    cd $script_path

    echo Preparing to compile and install PulseAudio $paVersion
    echo Grabbing pulseaudio deps
    sudo sed -i 's/#deb-src/deb-src/g' /etc/apt/sources.list
    sudo apt-get update -y
    paBuildDeps="ninja-build"
    # PulseAudio 17 needs meson >= 0.50; keep a meson that is already installed (e.g. from pip)
    if ! command -v meson > /dev/null; then
      paBuildDeps="$paBuildDeps meson"
    fi
    if ! sudo apt-get build-dep -y pulseaudio || ! sudo apt-get install -y $paBuildDeps; then
      echo Failed to install PulseAudio build dependencies, check logs above
      exit 1
    fi

    git clone $pulseaudioRepo
    if [[ $? -ne 0 ]]; then
      if [[ -d pulseaudio ]]; then
        echo pulseaudio already cloned, fetching tags
        git -C pulseaudio fetch --tags
      else
        echo pulseaudio clone error
        exit 1
      fi
    fi
    cd pulseaudio
    git checkout $paVersion
    if [[ $? -ne 0 ]]; then
      echo Unable to check out PulseAudio $paVersion
      exit 1
    fi

    # No imtu patch: PulseAudio 15+ handles the SCO packet size itself.
    mesonArgs="--prefix=$paPrefix \
      -Dbluez5=enabled -Dbluez5-ofono-headset=true -Dbluez5-native-headset=true -Dbluez5-gstreamer=disabled \
      -Dtests=false -Ddoxygen=false -Dman=false -Dgsettings=disabled \
      -Dsystemduserunitdir=$paPrefix/lib/systemd/user -Dudevrulesdir=$paPrefix/lib/udev/rules.d \
      -Dbashcompletiondir=no -Dzshcompletiondir=no"
    if [[ -d build17 ]]; then
      meson setup --reconfigure build17 $mesonArgs
    else
      meson setup build17 $mesonArgs
    fi
    if [[ $? -ne 0 ]]; then
      echo PulseAudio meson setup failed, check logs above
      exit 1
    fi

    ninja -C build17
    if [[ $? -ne 0 ]]; then
      echo PulseAudio build failed
      exit 1
    fi

    sudo ninja -C build17 install
    if [[ $? -ne 0 ]]; then
      echo PulseAudio install failed
      exit 1
    fi
    sudo ldconfig
    cd $script_path

    # Switch the user's pulseaudio.service to 17.0.
    # LD_LIBRARY_PATH is required: without it the daemon loads the system's older libpulse.
    # Comments stay on their own lines: systemd would pass a comment after ExecStart= to PulseAudio.
    dropinDir="$HOME/.config/systemd/user/pulseaudio.service.d"
    dropin="$dropinDir/pa17.conf"
    mkdir -p "$dropinDir"
    newDropin="$(mktemp)"
    cat > "$newDropin" <<EOT
# Run PulseAudio 17.0 (installed in $paPrefix by dash's install.sh) for wideband (mSBC) calls.
# Rollback: delete this file, run \`systemctl --user daemon-reload\`, then reboot.
[Service]
ExecStart=
ExecStart=$paPrefix/bin/pulseaudio --daemonize=no
# A frozen PulseAudio ignores SIGTERM. Kill it after 5 s instead of the default 90 s.
TimeoutStopSec=5
Environment=LD_LIBRARY_PATH=$paLibDir
EOT
    if [[ -f "$dropin" ]] && ! cmp -s "$newDropin" "$dropin"; then
      echo "Backing up existing $dropin to $dropin.bak"
      cp "$dropin" "$dropin.bak"
    fi
    mv "$newDropin" "$dropin"
    systemctl --user daemon-reload || echo "Run 'systemctl --user daemon-reload' as your desktop user"
    echo -e PulseAudio $paVersion installed in $paPrefix, enabled by $dropin
    echo -e Reboot to switch to it, do not just restart PulseAudio while a phone is connected.
    echo -e Reconnect the phone\'s Bluetooth afterwards so calls use wideband '(mSBC)\n'
fi


###############################  ofono  #########################
if [ $ofono = false ]
  then
    echo -e skipping ofono '\n'
  else
    echo Installing ofono
    sudo apt-get install -y ofono
    if [[ $? -eq 0 ]]; then
        echo -e ofono Installed ok '\n'
    else
        echo Package failed to install with error code $?, quitting check logs above
        exit 1
    fi
    # PulseAudio 17 from --pulseaudio reads its own default.pa
    paDefault=/etc/pulse/default.pa
    if [[ -f /opt/pulseaudio-17/etc/pulse/default.pa ]]; then
      paDefault=/opt/pulseaudio-17/etc/pulse/default.pa
    fi
    echo "Enabling Ofono in Pulse config $paDefault"
    sudo sed -i 's/load-module module-bluetooth-discover$/load-module module-bluetooth-discover headset=ofono/g' $paDefault
    # No echo cancelling or default devices here: the XVF3800 cancels echo on the chip, and
    # ~/.config/pulse/dash-audio.sh builds dash_out/dash_mic and sets the defaults (audio-setup.md).
fi

###############################  bluez  #########################
if [ $bluez = false ]
  then
    echo -e skipping bluez '\n'
  else
    #change to project root
    cd $script_path

    echo Installing bluez
    sudo apt-get install -y libdbus-1-dev libudev-dev libical-dev libreadline-dev libjson-c-dev
    wget www.kernel.org/pub/linux/bluetooth/bluez-5.63.tar.xz
    tar -xvf bluez-5.63.tar.xz bluez-5.63/
    rm bluez-5.63.tar.xz
    cd bluez-5.63
    ./configure --prefix=/usr --sysconfdir=/etc --localstatedir=/var --enable-library --disable-manpages --enable-deprecated
    make -j$(nproc)
    sudo make install
    cd ..
fi

###############################  AASDK #########################
if [ $aasdk = false ]; then
	echo -e Skipping aasdk '\n'
else
  #change to project root
  cd $script_path

  #clone aasdk
  git clone $aasdkRepo
  if [[ $? -eq 0 ]]; then
    echo -e Aasdk Cloned ok '\n'
  else
    cd aasdk
    if [[ $? -eq 0 ]]; then
      git pull $aasdkRepo
      echo -e Aasdk Cloned OK '\n'
      cd ..
    else
      echo Aasdk clone/pull error
      exit 1
    fi
  fi

  #change into aasdk folder
  echo -e moving to aasdk '\n'
  cd aasdk

  #apply set_FIPS_mode patch
  echo Apply set_FIPS_mode patch
  git apply $script_path/patches/aasdk_openssl-fips-fix.patch

  #create build directory
  echo Creating aasdk build directory
  mkdir build

  if [[ $? -eq 0 ]]; then
    echo -e aasdk build directory made
  else
    echo Unable to create aasdk build directory assuming it exists...
  fi

  cd build

  #beginning cmake
  cmake -DCMAKE_BUILD_TYPE=Release ../
  if [[ $? -eq 0 ]]; then
      echo -e Aasdk CMake completed successfully'\n'
  else
    echo Aasdk CMake failed with code $?
    exit 1
  fi

  #beginning make
  make -j$(nproc)

  if [[ $? -eq 0 ]]; then
    echo -e Aasdk Make completed successfully '\n'
  else
    echo Aasdk Make failed with code $?
    exit 1
  fi

  #begin make install
  sudo make install

  if [[ $? -eq 0 ]]
    then
    echo -e Aasdk installed ok'\n'
    echo
  else
    echo Aasdk install failed with code $?
    exit 1
  fi
  cd $script_path
fi

###############################  openauto  #########################
if [ $openauto = false ]; then
  echo -e skipping openauto'\n'
else
  echo Installing openauto

  #change to project root
  cd $script_path

  #clone openauto
  echo -e cloning openauto'\n'
  git clone $openautoRepo
  if [[ $? -eq 0 ]]; then
    echo -e cloned OK'\n'
  else
    cd openauto
    if [[ $? -eq 0 ]]; then
      git pull $openautoRepo
      if [[ $? -eq 0 ]]; then
        echo -e Openauto cloned OK'\n'
      else
        # Typically local changes that conflict with the update. The build continues with the code as it is.
        echo -e WARNING: git pull of openauto failed, building the local checkout as it is'\n'
      fi
      cd ..
    else
      echo Openauto clone/pull error
      exit 1
    fi
  fi

  cd openauto

  #create build directory
  echo Creating openauto build directory
  mkdir build

  if [[ $? -eq 0 ]]; then
    echo -e openauto build directory made
  else
    echo Unable to create openauto build directory assuming it exists...
  fi

  cd build

  echo Beginning openauto cmake
  cmake ${installArgs} -DGST_BUILD=true ../
  if [[ $? -eq 0 ]]; then
    echo -e Openauto CMake OK'\n'
  else
    echo Openauto CMake failed with error code $?
    exit 1
  fi

  echo Beginning openauto make
  make -j$(nproc)

  if [[ $? -eq 0 ]]; then
    echo -e Openauto make OK'\n'
  else
    echo Openauto make failed with error code $?
    exit 1
  fi

  #run make install
  echo Beginning make install
  sudo make install
  if [[ $? -eq 0 ]]; then
    echo -e Openauto installed ok'\n'
  else
    echo Openauto make install failed with error code $?
    exit 1
  fi

  # `make install` puts the library into /usr/local/lib/lib/, where the dynamic loader does not look.
  # Install the library just built into /usr/local/lib itself and point libopenauto.so.2 at it.
  echo Installing libopenauto into /usr/local/lib
  newLib=$(readlink ../lib/libopenauto.so.2)
  if [[ -z "$newLib" || ! -f "../lib/$newLib" ]]; then
    echo Could not find the openauto library just built in $(realpath ../lib)
    exit 1
  fi
  # Older versions left in /usr/local/lib can be picked by ldconfig as libopenauto.so.2; keep them in a subfolder.
  sudo mkdir -p /usr/local/lib/openauto-backup
  for oldLib in /usr/local/lib/libopenauto.so.2.1.*; do
    if [[ -e "$oldLib" && "$(basename "$oldLib")" != "$newLib" ]]; then
      echo "Moving old $(basename "$oldLib") to /usr/local/lib/openauto-backup/"
      sudo mv -f "$oldLib" /usr/local/lib/openauto-backup/
    fi
  done
  # `install` replaces the files instead of overwriting them in place, so a running dash is not affected.
  sudo install -m 644 "../lib/$newLib" ../lib/libbtservice_proto.so /usr/local/lib/
  sudo ln -sf "$newLib" /usr/local/lib/libopenauto.so.2
  sudo ln -sf libopenauto.so.2 /usr/local/lib/libopenauto.so
  sudo ldconfig
  if [[ "$(readlink /usr/local/lib/libopenauto.so.2)" == "$newLib" ]]; then
    echo -e Installed /usr/local/lib/$newLib'\n'
  else
    echo libopenauto.so.2 points to $(readlink /usr/local/lib/libopenauto.so.2) instead of $newLib
    exit 1
  fi
  cd $script_path
fi


###############################  dash  #########################
if [ $dash = false ]; then
	echo -e Skipping dash'\n'
else

  #change to project root
  cd $script_path

  #create build directory
  echo Creating dash build directory
  mkdir build

  if [[ $? -eq 0 ]]; then
    echo -e dash build directory made
  else
    echo Unable to create dash build directory assuming it exists...
  fi

  cd build

	echo -e Installing dash'\n'
  echo Running CMake for dash
  # Build against the openauto checkout next to dash. Without this, Findopenauto.cmake falls back to
  # whatever it finds under /usr/local (headers in /usr/local/include/include), which can be an older version.
  openautoArgs=""
  if [[ -f "$script_path/openauto/include/OpenautoLog.hpp" ]]; then
    openautoArgs="-DOPENAUTO_INCLUDE_DIR=$script_path/openauto/include -DOPENAUTO_LIB_DIR=$script_path/openauto/lib"
  fi
  cmake ${installArgs} ${openautoArgs} -DGST_BUILD=TRUE ../
  if [[ $? -eq 0 ]]; then
    echo -e Dash CMake OK'\n'
  else
    echo Dash CMake failed with error code $?
    exit 1
  fi

  echo Running Dash make
  make -j$(nproc)
  
  if [[ $? -eq 0 ]]; then
      echo -e Dash make ok, executable can be found ../bin/dash
      echo

      #check and add usb rules for openauto if they dont exist
      echo Checking if permissions exist
      #udev rule to be created below, change as needed
      FILE=/etc/udev/rules.d/51-dashusb.rules
      if [[ ! -f "$FILE" ]]; then
          # OPEN USB RULE, CREATE MORE SECURE RULE IF REQUIRED
          echo "SUBSYSTEM==\"usb\", ATTR{idVendor}==\"*\", ATTR{idProduct}==\"*\", MODE=\"0660\", GROUP=\"plugdev\"" | sudo tee $FILE
        if [[ $? -eq 0 ]]; then
            echo -e Permissions created'\n'
          else
            echo -e Unable to create permissions'\n'
        fi
        else
          echo -e Rules exists'\n'
      fi
    else
      echo Dash make failed with error code $?
      exit 1
  fi
  cd $script_path

  #Raspberry Pi addons 
  if $isRpi; then
    read -p "View select Raspberry Pi enhancements? (y/N) " choice
    if [[ $choice == "y" || $choice == "Y" ]]; then
      ./rpi.sh
    else
      echo "Continuing"
    fi
  fi

  #Autostart options
  read -p "View autostart options? (y/N) " choice
  if [[ $choice == "y" || $choice == "Y" ]]; then
    ./autostart.sh
  else
    echo "Continuing"
  fi

  read -p "Build complete! Run application? (y/N) " choice
  if [[ $choice == "y" || $choice == "Y" ]]; then
    ./bin/dash
    if [[ $? -eq 1 ]]; then
      echo "Something went wrong! You may need to set up Xorg/X11"
      exit 1
    else
      exit 0
    fi
  else
     echo "Exiting. Check autostart.sh and rpi.sh for more options"
     exit 0
  fi
fi
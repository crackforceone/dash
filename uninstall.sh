#!/bin/bash

#Help text
display_help() {
    echo
    echo "   --aasdk          uninstall aasdk"
    echo "   --openauto       uninstall openauto "
    echo "   --dash           uninstall dash "
    echo "   --pulseaudio     uninstall PulseAudio 17.0 (or an older make-built pulseaudio)"
    echo "   --bluez          uninstall bluez"
    echo "   --ofono          uninstall ofono"
    echo "   --all            uninstall all components "
    echo
}

script_path=$(dirname "$(realpath -s "$0")")

#check to see if there are any arguments supplied, if none are supplied run full install
if [ $# -gt 0 ]; then
  #initialize all arguments to false before looping to find which are available
  aasdk=false
  openauto=false
  dash=false
  pulseaudio=false
  bluez=false
  ofono=false
    while [ "$1" != "" ]; do
        case $1 in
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
            -h | --help )           display_help
                                    exit
                                    ;;
            * )                     display_help
                                    exit 1
        esac
        shift
    done
else
    echo -e Full uninstall running'\n'
    aasdk=true
    openauto=true
    dash=true
    pulseaudio=true
    bluez=true
    ofono=true
fi

if [ $pulseaudio = true ] && [ -d "$script_path/pulseaudio" ]; then
    echo "Uninstalling pulseaudio"
    cd pulseaudio
    if [ -d build17 ]; then
        sudo ninja -C build17 uninstall
    else
        sudo make uninstall
    fi
    cd ..
    sudo rm -rv pulseaudio
    if [ -f "$HOME/.config/systemd/user/pulseaudio.service.d/pa17.conf" ]; then
        echo "Removing PulseAudio 17 systemd user drop-in"
        rm -v "$HOME/.config/systemd/user/pulseaudio.service.d/pa17.conf"
        systemctl --user daemon-reload || true
        echo "Reboot to go back to the system PulseAudio"
    fi
fi

if [ $ofono = true ] && [[ $(dpkg -l ofono 2> /dev/null) ]]; then
    echo "Uninstalling ofono"
    sudo apt purge -y ofono
    echo "Removing pulse config enhancemnets"
    for paDefault in /etc/pulse/default.pa /opt/pulseaudio-17/etc/pulse/default.pa; do
        if [ -f "$paDefault" ]; then
            sudo sed -i 's/ headset=ofono//g' "$paDefault"
            sudo sed -i '/### Echo cancel and noise reduction/,/.endif/d' "$paDefault"
        fi
    done
fi

if [ $bluez = true ] && [ -d "$script_path/bluez-5.63" ]; then
    echo "Uninstalling bluez-5.63"
    cd bluez-5.63
    sudo make uninstall
    cd ..
    rm -rv bluez-5.63
fi

if [ $aasdk = true ] && [ -d "$script_path/aasdk/build" ]; then
    echo "Removing aasdk"
    cd aasdk/build
    xargs sudo rm < install_manifest.txt
    cd ../..
    sudo rm -rv aasdk
fi

if [ $openauto = true ] && [ -d "$script_path/openauto/build" ]; then
    echo "Removing openauto"
    cd openauto/build
    xargs sudo rm < install_manifest.txt
    cd ../..
    sudo rm -rv openauto
fi

if [ $dash = true ] && [ -d "$script_path/bin" ]; then
    echo "Removing dash binary"
    rm -rv bin build
    if [ -f "$HOME/Desktop/dash.desktop" ]; then
        echo "Removing desktop shortcut"
        rm -v $HOME/Desktop/dash.desktop
    fi
    if [ -f "/etc/systemd/system/dash.service" ]; then
        echo "Removing Systemd daemon"
        sudo systemctl stop dash.service || true
        sudo systemctl disable dash.service || true
        sudo systemctl unmask dash.service || true
    fi
    if [ -f $HOME/run_dash.sh ]; then
        echo "Removing xinit runner and bashrc line"
        rm -v $HOME/run_dash.sh
        sed -i '/### xinit/,/fi/d' $HOME/.bashrc
    fi
fi
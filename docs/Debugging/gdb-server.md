---
description: "How to debug a PlayStation program with GDB and PCSX-Redux, with setup steps for VS Code, Geany and CLion on Windows and Linux."
---

# GDB server 

The GDB server allows you to set breakpoints  and control your PSX program's execution from your gdb compatible IDE.

## Enabling the GDB server

![Enable gdb server](./images/gdb-server-enable.png)  

In PCSX-Redux:  `Configuration > Emulation > Enable GDB Server`.   

Make sure the debugger is also enabled, either from the configuration menu or with the `-debugger` command line flag. Without it, the server refuses breakpoint and watchpoint requests (`Z` packets) with an error.  

![enable debugger/gdb](./images/pcsx_enable_debugger.png)  

## GDB setup

You need `gdb-multiarch` on your system :

### Windows

Download a pre-compiled version from here : [https://static.grumpycoder.net/pixel/gdb-multiarch-windows/](https://static.grumpycoder.net/pixel/gdb-multiarch-windows/)

### GNU/Linux

#### Debian based

Install via your package manager :

```bash
# Debian derivative; Ubuntu, Mint...
sudo apt install gdb-multiarch
```

#### Arch based

On Arch based distributions, multiarch is now [enabled by default](https://gitlab.archlinux.org/archlinux/packaging/packages/gdb/-/blob/main/PKGBUILD?ref_type=heads#L50) in regular builds and you don't need to install a specific version anymore.  
You can install the 'gdb' package with `pacman` :  
```
sudo pacman -S gdb
```

## IDE setup

### MS VScode

  * Install the `Native debug`  extension :  
  [https://marketplace.visualstudio.com/items?itemName=webfreak.debug](https://marketplace.visualstudio.com/items?itemName=webfreak.debug)

![VScode native debg extension](./images/vscode_native_debug.png)  

  * Adapt your `launch.json` file to your environment :  
  A sample `launch.json` file is available [here](https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json).  
  This should go in `your-project/.vscode/`.  
  
  You need to adapt the values of `"executable"`, `"gdbpath"` and `"autorun"` according to your system :
  
#### executable

  This is the path to your `.elf` executable :  
```json
   "executable": "HelloWorld.elf",
```
  [https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L153](https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L153) 

#### gdbpath

  This the path to the `gdb-multiarch` executable:  
```json
   "gdbpath": "/usr/bin/gdb-multiarch",
```
  [https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L154-L157](https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L154-L157)

#### autorun

```json
   "autorun": [
    "monitor reset shellhalt",
    [...]
    "load your-file.elf",
```

  Make sure that `"load your-file.elf"` corresponds to the `"executable"` value.  
  
  [https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L159-L165](https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L159-L165)
  
  By default, using `localhost` should work, but if encountering trouble, try using your computer's local IP (e.g; 192.168.x.x, 10.0.x.x, etc.)

  [https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L150](https://github.com/grumpycoders/pcsx-redux/blob/a3bebd490388130e924124cdfeff3bc46b6149d9/.vscode/launch.json#L150)

![gdb debugging](./images/pcsx-gdb-debug.png)

### Geany

Make sure you installed the [official plugins](https://www.geany.org/download/releases/#geany-plugins-releases) and enable the `Scope debugger`.

To enable the plugin, open Geany, go to `Tools > Plugin manager` and enable `Scope Debugger`.

You can find the debugging facilities  in the `Debug` menu ;

![geany program setup](./images/geany-gdb-scope-menu.png)

You can find the plugin's documentation here : [https://plugins.geany.org/scope.html](https://plugins.geany.org/scope.html)

#### .gdbinit

Create a `.gdbinit` file at the root of your project with the following content, adapting the path to your `elf` file and the gdb server's ip.

```
target remote localhost:3333
symbol-file /path/to/your/executable.elf
monitor reset shellhalt
load /path/to/your/executable.elf
```

#### Plugin configuration 

In Geany : `Debug > Setup Program` :  

![geany program setup](./images/geany-gdb-scope-options.png)

### CLion

Open the Run/Debug Configurations menu, which you can find here:

![run/debug configurations menu](./images/clion-edit-configurations.png)

Then, add a new Remote Debug configuration:

![add new remote debug](./images/clion-add-new-configuration.png)

Finally, set your new configuration up:

![config set up](./images/clion-remote-debug-setup.png)

#### .gdbinit

Create a `.gdbinit` file at the root of your project with the following content, adapting the path to your `elf` file.

```
define target remote
target extended-remote $arg0
symbol-file /path/to/your/executable.elf
monitor reset shellhalt
load /path/to/your/executable.elf
end
```

## Beginning Debugging

Launch `pcsx-redux`, then run the debugger from your IDE. It should load the `elf` file, and execute until the next breakpoint.

### Starting debugging in Geany

<video width="640" height="360" controls>
  <source src="https://archive.org/download/pcsx_redux_geany_gdb/pcsx_redux_geany_gdb.webm" type="video/webm">
Your browser does not support the video tag.
</video>

Source :  
[https://archive.org/details/pcsx_redux_geany_gdb](https://archive.org/details/pcsx_redux_geany_gdb)


## Watchpoints

Write, read and access watchpoints (`watch`, `rwatch` and `awatch` in gdb) cover the full length gdb requests, so watching a whole struct or array stops on an access anywhere in it. A watchpoint of length 0, or one wrapping around the end of the address space, is refused with an error.

## Additional tools

[https://github.com/cyrus-and/gdb-dashboard/](https://github.com/cyrus-and/gdb-dashboard/)

# System-wide settings for fish, as /etc/profile sets them for sh and bash login shells
if status is-login
    set -gx PATH /bin /sbin /usr/bin /usr/vos/bin
    set -gx PAGER less
    set -gx EDITOR vi
    set -gx VISUAL vi
    set -gx LANG C.UTF-8
    umask 022
    test -f /etc/motd; and cat /etc/motd
end
set -g fish_greeting # /etc/motd is the greeting

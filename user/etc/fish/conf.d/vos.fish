# System-wide settings for fish, as /etc/profile sets them for sh and bash login shells
if status is-login
    set -gx PATH /bin /sbin /usr/bin /usr/vos/bin
    set -gx PAGER less
    set -gx EDITOR vi
    set -gx VISUAL vi
    set -gx LANG C.UTF-8
    umask 022
end
set -g fish_greeting # login prints /etc/motd
# vOS has no man pages. Without this folder, fish's first interactive start runs a Python script
# in the background to make completions from them, finds none, and tries again every time.
if status is-interactive; and set -q __fish_user_data_dir; and not test -d $__fish_user_data_dir/generated_completions
    mkdir -p $__fish_user_data_dir/generated_completions
end

# System-wide settings for interactive Bash shells
case $- in
    *i*) ;;
    *) return ;;
esac

shopt -s checkwinsize histappend globstar
HISTSIZE=2000
HISTFILESIZE=4000
HISTCONTROL=ignoreboth

if [ "$EUID" -eq 0 ]; then
    PS1='\[\e[1;31m\]\u@\h\[\e[0m\]:\[\e[1;34m\]\w\[\e[0m\]# '
else
    PS1='\[\e[1;32m\]\u@\h\[\e[0m\]:\[\e[1;34m\]\w\[\e[0m\]$ '
fi

alias ls='ls --color=auto'
alias ll='ls -l'
alias la='ls -lA'
alias grep='grep --color=auto'

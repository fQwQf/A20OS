# A20OS default profile for new accounts.
umask 022
if [ -n "$BASH_VERSION" ]; then
    PS1='\u@\h:\w\$ '
elif [ -n "$ZSH_VERSION" ]; then
    PS1='%n@%m:%~%# '
fi
export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin

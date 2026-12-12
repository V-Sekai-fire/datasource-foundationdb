# fdbmonitor and backup_agent are installed under /usr/lib/foundationdb, which SELinux labels lib_t.
# systemd does not move a process started from a lib_t file out of init_t, and init_t may not connect to
# port 4500 (ipsecnat_port_t), so backup_agent is denied every second and backups never run. Label the
# directory bin_t so fdbmonitor and its children run as unconfined_service_t, like fdbserver in /usr/sbin.
if command -v selinuxenabled >/dev/null 2>&1 && selinuxenabled; then
    if command -v semanage >/dev/null 2>&1; then
        semanage fcontext -l -C 2>/dev/null | grep -qF '/usr/lib/foundationdb(/.*)?' ||
            semanage fcontext -a -t bin_t '/usr/lib/foundationdb(/.*)?' >/dev/null 2>&1
        restorecon -R /usr/lib/foundationdb >/dev/null 2>&1
    else
        # Without semanage the label does not survive a full relabel, but it is right until then.
        chcon -R -t bin_t /usr/lib/foundationdb >/dev/null 2>&1
    fi
fi

if [ $1 -eq 1 ]; then
    if [ ! -f /etc/foundationdb/fdb.cluster ]; then
      description=$(LC_CTYPE=C tr -dc A-Za-z0-9 < /dev/urandom | head -c 8)
      random_str=$(LC_CTYPE=C tr -dc A-Za-z0-9 < /dev/urandom | head -c 8)
      echo $description:$random_str@127.0.0.1:4500 > /etc/foundationdb/fdb.cluster
      chown -R foundationdb:foundationdb /etc/foundationdb/
      chmod 0664 /etc/foundationdb/fdb.cluster
      NEWDB=1
    fi

    /usr/bin/systemctl enable foundationdb >/dev/null 2>&1
    /usr/bin/systemctl start foundationdb >/dev/null 2>&1

    if [ "$NEWDB" != "" ]; then
        /usr/bin/fdbcli -C /etc/foundationdb/fdb.cluster --exec "configure new single memory" --timeout 20 >/dev/null 2>&1
    fi
else
    /usr/bin/systemctl condrestart foundationdb >/dev/null 2>&1
fi
exit 0


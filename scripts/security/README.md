# Mo 62A 客户卡首次启动与镜像验签

将固件烧到 SD 卡。首次上电前，可在 BOOT 分区的 sysconfig.txt 填写 user_password，新密码至少 12 个字符并含三类字符，常见字典词和过多重复字符会被拒绝。可选的 user_ssh_key 接受一整行 OpenSSH 公钥。文件保存在本地，完成首次配置后由板端清理。请勿复制已配置或已启动的卡用于批量出货。

未预设密码时，从调试串口（115200，8N1）按提示输入两次。独立的首次设置启动目标等待本地配置，成功后创建本机 SSH 主机密钥、输出公钥指纹并自动重启。正常启动后再使用 SSH，以管理员账户登录。sudo 使用当前账户密码。错误密码在 15 分钟内累计 5 次后锁定 10 分钟。第一轮板测应核对串口显示的 ED25519 指纹与 SSH 连接的指纹一致。

蓝牙 UART 初始化和 BlueZ 自启默认关闭。有需要时，管理员执行下面的命令。先移除 D-Bus 别名的本地屏蔽，enable 会恢复 BlueZ 声明的别名。

    sudo systemctl unmask dbus-org.bluez.service
    sudo systemctl enable --now rtk-hciattach.service bluetooth.service

正式发布的镜像附带单行 SHA-256 清单 `<镜像>.sha256` 和它的 OpenPGP 分离签名 `<镜像>.sha256.sig`。发布签名公钥为本目录的 `mo62a-release-signing-key.gpg`：

    InHand Mo62A Firmware Release Signing Key
    Ed25519，指纹 C8DF F666 B62E D518 696B  CCE6 E8C8 421A 061C 3C72，有效期至 2029-11-29

指纹同时写在每个 Release 的说明中。烧卡前先核对指纹，再把清单和签名放在镜像旁，运行下列命令，看到有效签名和镜像文件名后的 OK 才交给烧卡工具：

    ./verify-image mo62a-release-signing-key.gpg mo62a-trixie-xfce-VERSION.img.xz

签名私钥由发布方离线保管，不进入仓库或 CI。打 Tag 后 CI 生成草稿 Release，发布方下载草稿镜像，在发布工作站用 `sign-image <指纹> <镜像>` 生成清单和签名，上传到草稿后再板测并公开。自行编译镜像的用户不需要这把私钥，可以用自己的密钥签名，或不签名。此校验覆盖下载到写卡前的整包真实性与完整性。APT 软件包仍使用 Debian 的签名元数据。Secure Boot、启动介质的物理写保护及断电回滚属于其他机制。

AES-256 是板上加密能力。SSH 的实际会话密钥由所协商的密钥交换和派生过程产生，SSH 主机密钥用于身份认证，两者用途不同。实测时记录所选协议和算法及系统熵源，不能据此推定所有应用都启用了 AES-256。

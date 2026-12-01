using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Runtime.InteropServices;
using System.Security.Principal;
using System.Text;
using System.Text.Json;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;
using Microsoft.Win32;

namespace GameAutoSuspend
{
    internal static class Native
    {
        public const uint PROCESS_SUSPEND_RESUME = 0x0800;
        public const uint TH32CS_SNAPPROCESS = 0x00000002;
        public const int SW_MINIMIZE = 6;
        public const int SW_RESTORE = 9;
        public const int WM_HOTKEY = 0x0312;
        public const uint MOD_CONTROL = 0x0002;
        public const uint MOD_ALT = 0x0008;
        public const int HOTKEY_ID = 0x5A54;
        public const uint VK_U = 0x55;

        [DllImport("ntdll.dll", SetLastError = true)]
        public static extern int NtSuspendProcess(IntPtr ProcessHandle);

        [DllImport("ntdll.dll", SetLastError = true)]
        public static extern int NtResumeProcess(IntPtr ProcessHandle);

        [DllImport("kernel32.dll", SetLastError = true)]
        public static extern IntPtr OpenProcess(uint dwDesiredAccess, [MarshalAs(UnmanagedType.Bool)] bool bInheritHandle, int dwProcessId);

        [DllImport("kernel32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool CloseHandle(IntPtr hObject);

        [DllImport("user32.dll")]
        public static extern IntPtr GetForegroundWindow();

        [DllImport("user32.dll")]
        public static extern uint GetWindowThreadProcessId(IntPtr hWnd, out int lpdwProcessId);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool ShowWindow(IntPtr hWnd, int nCmdShow);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool SetForegroundWindow(IntPtr hWnd);

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool IsWindow(IntPtr hWnd);

        [DllImport("user32.dll", CharSet = CharSet.Unicode)]
        public static extern int GetWindowText(IntPtr hWnd, StringBuilder text, int count);

        [DllImport("kernel32.dll", SetLastError = true)]
        public static extern IntPtr CreateToolhelp32Snapshot(uint dwFlags, uint th32ProcessID);

        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern bool Process32First(IntPtr hSnapshot, ref PROCESSENTRY32 lppe);

        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern bool Process32Next(IntPtr hSnapshot, ref PROCESSENTRY32 lppe);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool RegisterHotKey(IntPtr hWnd, int id, uint fsModifiers, uint vk);

        [DllImport("user32.dll", SetLastError = true)]
        [return: MarshalAs(UnmanagedType.Bool)]
        public static extern bool UnregisterHotKey(IntPtr hWnd, int id);

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        public struct PROCESSENTRY32
        {
            public uint dwSize;
            public uint cntUsage;
            public uint th32ProcessID;
            public IntPtr th32DefaultHeapID;
            public uint th32ModuleID;
            public uint cntThreads;
            public uint th32ParentProcessID;
            public int pcPriClassBase;
            public uint dwFlags;

            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)]
            public string szExeFile;
        }
    }

    internal sealed class ProcInfo
    {
        public int Pid;
        public int Parent;
        public string Name;
    }

    internal sealed class AppSettings
    {
        public int HideDelayMs { get; set; } = 300;
        public int ResumeDelayMs { get; set; } = 300;
        public int DebounceMs { get; set; } = 600;
        public bool IncludeLauncher { get; set; } = true;
    }

    internal static class Program
    {
        [STAThread]
        private static void Main()
        {
            ApplicationConfiguration.Initialize();
            Application.Run(new MainForm());
        }
    }

    internal sealed class MainForm : Form
    {
        private static readonly HashSet<string> ForbiddenNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase)
        {
            "explorer.exe", "dwm.exe", "csrss.exe", "winlogon.exe", "services.exe", "lsass.exe",
            "smss.exe", "svchost.exe", "wininit.exe", "fontdrvhost.exe", "audiodg.exe",
            "sihost.exe", "taskhostw.exe", "runtimebroker.exe", "searchindexer.exe",
            "spoolsv.exe", "ctfmon.exe", "applicationframehost.exe", "shellexperiencehost.exe",
            "startmenuexperiencehost.exe", "lockapp.exe", "logonui.exe", "userinit.exe",
            "wudfhost.exe", "conhost.exe", "system", "registry", "memory compression",
            "discord.exe", "discordhook.exe", "obs64.exe", "obs32.exe", "gamebar.exe",
            "gamebarft.exe", "xboxgamebar.exe", "nvspcap.exe", "nvspcap64.exe", "rtsshooks64.exe"
        };

        private readonly string selfName = Path.GetFileName(Application.ExecutablePath).ToLowerInvariant();
        private readonly int selfPid = Process.GetCurrentProcess().Id;
        private readonly SemaphoreSlim opGate = new SemaphoreSlim(1, 1);

        private AppSettings settings = new AppSettings();
        private NotifyIcon tray;
        private ContextMenuStrip trayMenu;
        private ToolStripMenuItem trayMonitorItem;
        private System.Windows.Forms.Timer pollTimer;
        private System.Windows.Forms.Timer captureTimer;

        private Label lblTitle, lblAdmin, lblState, lblMessage, lblTree;
        private TextBox txtProc, txtPid, txtTitle, txtManualName;
        private ListBox lstTree;
        private NumericUpDown nudHide, nudResume, nudDebounce;
        private CheckBox chkLauncher;
        private Button btnCapture, btnBind, btnPause, btnResumeNow, btnExit;

        private int targetPid;
        private IntPtr targetHwnd = IntPtr.Zero;
        private bool captured;
        private bool monitoring = true;
        private bool frozen;
        private bool freezing;
        private bool resuming;
        private bool exiting;
        private List<int> frozenPids = new List<int>();
        private DateTime awaySince = DateTime.MinValue;
        private DateTime treeUpdated = DateTime.MinValue;
        private List<ProcInfo> cachedTree = new List<ProcInfo>();
        private int captureCountdown;

        private static readonly string SettingsPath = Path.Combine(
            Environment.GetFolderPath(Environment.SpecialFolder.ApplicationData),
            "GameAutoSuspend", "settings.json");

        public MainForm()
        {
            Text = "游戏失焦自动挂起 · GameAutoSuspend v1.0";
            StartPosition = FormStartPosition.CenterScreen;
            Size = new Size(700, 620);
            MinimumSize = new Size(620, 560);
            FormBorderStyle = FormBorderStyle.FixedDialog;
            MaximizeBox = false;
            BackColor = Color.FromArgb(248, 249, 251);
            Font = new Font("Microsoft YaHei UI", 9F);

            LoadSettings();
            BuildUi();
            BuildTray();

            pollTimer = new System.Windows.Forms.Timer { Interval = 200 };
            pollTimer.Tick += PollTimer_Tick;
            pollTimer.Start();

            captureTimer = new System.Windows.Forms.Timer { Interval = 1000 };
            captureTimer.Tick += CaptureTimer_Tick;

            SystemEvents.SessionEnding += SystemEvents_SessionEnding;
            AppDomain.CurrentDomain.ProcessExit += CurrentDomain_ProcessExit;

            bool admin = new WindowsPrincipal(WindowsIdentity.GetCurrent())
                .IsInRole(WindowsBuiltInRole.Administrator);
            lblAdmin.Text = admin ? "权限：管理员（推荐）" : "权限：普通用户（挂起系统/其他用户进程可能失败）";
            lblAdmin.ForeColor = admin ? Color.FromArgb(23, 128, 72) : Color.FromArgb(190, 90, 20);

            Note("就绪。点击「捕获当前窗口」后切到游戏窗口，3 秒后自动绑定。");
            if (!admin)
                tray.ShowBalloonTip(5000, "GameAutoSuspend",
                    "当前不是管理员权限，挂起受保护进程可能失败。建议以管理员身份运行。",
                    ToolTipIcon.Warning);
        }

        private void BuildUi()
        {
            lblTitle = new Label
            {
                Text = "游戏失焦自动挂起（进程级冻结 / 恢复）",
                Font = new Font("Microsoft YaHei UI", 14F, FontStyle.Bold),
                Location = new Point(18, 14), Size = new Size(640, 30)
            };
            Controls.Add(lblTitle);

            lblAdmin = new Label { Location = new Point(18, 48), Size = new Size(640, 20) };
            Controls.Add(lblAdmin);

            var grpTarget = new GroupBox { Text = "目标游戏", Location = new Point(18, 80), Size = new Size(650, 150) };
            grpTarget.Controls.Add(new Label { Text = "进程：", Location = new Point(12, 26), Size = new Size(60, 20) });
            txtProc = new TextBox { Location = new Point(74, 23), Size = new Size(220, 23), ReadOnly = true };
            grpTarget.Controls.Add(txtProc);
            grpTarget.Controls.Add(new Label { Text = "PID：", Location = new Point(310, 26), Size = new Size(50, 20) });
            txtPid = new TextBox { Location = new Point(360, 23), Size = new Size(80, 23), ReadOnly = true };
            grpTarget.Controls.Add(txtPid);
            grpTarget.Controls.Add(new Label { Text = "窗口标题：", Location = new Point(12, 58), Size = new Size(70, 20) });
            txtTitle = new TextBox { Location = new Point(82, 55), Size = new Size(558, 23), ReadOnly = true };
            grpTarget.Controls.Add(txtTitle);
            btnCapture = new Button { Text = "捕获当前窗口（3 秒后）", Location = new Point(12, 92), Size = new Size(180, 32) };
            btnCapture.Click += BtnCapture_Click;
            grpTarget.Controls.Add(btnCapture);
            grpTarget.Controls.Add(new Label { Text = "手动绑定进程名：", Location = new Point(206, 99), Size = new Size(110, 20) });
            txtManualName = new TextBox { Location = new Point(318, 95), Size = new Size(150, 23), PlaceholderText = "例如 game.exe" };
            grpTarget.Controls.Add(txtManualName);
            btnBind = new Button { Text = "绑定", Location = new Point(480, 93), Size = new Size(70, 28) };
            btnBind.Click += BtnBind_Click;
            grpTarget.Controls.Add(btnBind);
            Controls.Add(grpTarget);

            var grpState = new GroupBox { Text = "状态", Location = new Point(18, 242), Size = new Size(650, 170) };
            lblState = new Label
            {
                Text = "未捕获", Font = new Font("Microsoft YaHei UI", 18F, FontStyle.Bold),
                Location = new Point(14, 24), Size = new Size(200, 40), ForeColor = Color.Gray
            };
            grpState.Controls.Add(lblState);
            lblTree = new Label { Text = "进程树：未捕获", Location = new Point(230, 32), Size = new Size(400, 24) };
            grpState.Controls.Add(lblTree);
            lstTree = new ListBox { Location = new Point(14, 72), Size = new Size(360, 86), IntegralHeight = false };
            grpState.Controls.Add(lstTree);
            lblMessage = new Label
            {
                Text = "", Location = new Point(390, 74), Size = new Size(248, 84),
                ForeColor = Color.FromArgb(70, 70, 70), AutoEllipsis = true
            };
            grpState.Controls.Add(lblMessage);
            Controls.Add(grpState);

            var grpSettings = new GroupBox { Text = "设置（毫秒）", Location = new Point(18, 424), Size = new Size(650, 104) };
            grpSettings.Controls.Add(new Label { Text = "冻结前最小化等待", Location = new Point(12, 28), Size = new Size(120, 20) });
            nudHide = new NumericUpDown { Location = new Point(12, 50), Size = new Size(100, 23), Minimum = 0, Maximum = 10000, Value = settings.HideDelayMs };
            grpSettings.Controls.Add(nudHide);
            grpSettings.Controls.Add(new Label { Text = "解冻后还原等待", Location = new Point(132, 28), Size = new Size(110, 20) });
            nudResume = new NumericUpDown { Location = new Point(132, 50), Size = new Size(100, 23), Minimum = 0, Maximum = 10000, Value = settings.ResumeDelayMs };
            grpSettings.Controls.Add(nudResume);
            grpSettings.Controls.Add(new Label { Text = "失焦判定等待", Location = new Point(252, 28), Size = new Size(90, 20) });
            nudDebounce = new NumericUpDown { Location = new Point(252, 50), Size = new Size(100, 23), Minimum = 100, Maximum = 10000, Value = settings.DebounceMs };
            grpSettings.Controls.Add(nudDebounce);
            chkLauncher = new CheckBox
            {
                Text = "连同启动器 / 同父进程一起冻结",
                Location = new Point(380, 48), Size = new Size(250, 28), Checked = settings.IncludeLauncher
            };
            grpSettings.Controls.Add(chkLauncher);
            Controls.Add(grpSettings);

            btnPause = new Button { Text = "暂停监控", Location = new Point(18, 542), Size = new Size(130, 34) };
            btnPause.Click += BtnPause_Click;
            Controls.Add(btnPause);
            btnResumeNow = new Button
            {
                Text = "立即恢复 / 紧急解冻", Location = new Point(160, 542), Size = new Size(190, 34),
                BackColor = Color.FromArgb(255, 235, 235)
            };
            btnResumeNow.Click += BtnResumeNow_Click;
            Controls.Add(btnResumeNow);
            btnExit = new Button { Text = "退出并恢复所有进程", Location = new Point(362, 542), Size = new Size(190, 34) };
            btnExit.Click += (s, e) => Close();
            Controls.Add(btnExit);

            Controls.Add(new Label
            {
                Text = "应急热键 Ctrl+Alt+U：任何情况下立即解冻。内置白名单：系统进程 / 本工具 / Discord / OBS 等绝不冻结。",
                Location = new Point(18, 586), Size = new Size(650, 24), ForeColor = Color.FromArgb(90, 90, 90)
            });

            nudHide.ValueChanged += Settings_Changed;
            nudResume.ValueChanged += Settings_Changed;
            nudDebounce.ValueChanged += Settings_Changed;
            chkLauncher.CheckedChanged += Settings_Changed;
        }

        private void BuildTray()
        {
            tray = new NotifyIcon
            {
                Icon = SystemIcons.Application,
                Text = "游戏失焦自动挂起 · GameAutoSuspend",
                Visible = true
            };
            trayMenu = new ContextMenuStrip();
            trayMenu.Items.Add("显示 / 隐藏窗口", null, (s, e) =>
            {
                if (Visible) Hide(); else { Show(); WindowState = FormWindowState.Normal; Activate(); }
            });
            trayMenu.Items.Add("立即恢复 / 紧急解冻 (Ctrl+Alt+U)", null, (s, e) => Resume(true));
            trayMonitorItem = (ToolStripMenuItem)trayMenu.Items.Add("暂停监控", null, (s, e) => ToggleMonitoring());
            trayMenu.Items.Add(new ToolStripSeparator());
            trayMenu.Items.Add("退出并恢复所有进程", null, (s, e) => Close());
            tray.ContextMenuStrip = trayMenu;
            tray.DoubleClick += (s, e) => { Show(); WindowState = FormWindowState.Normal; Activate(); };
        }

        private void Settings_Changed(object sender, EventArgs e)
        {
            settings.HideDelayMs = (int)nudHide.Value;
            settings.ResumeDelayMs = (int)nudResume.Value;
            settings.DebounceMs = (int)nudDebounce.Value;
            settings.IncludeLauncher = chkLauncher.Checked;
            SaveSettings();
        }

        private void LoadSettings()
        {
            try
            {
                if (File.Exists(SettingsPath))
                    settings = JsonSerializer.Deserialize<AppSettings>(File.ReadAllText(SettingsPath)) ?? new AppSettings();
            }
            catch { settings = new AppSettings(); }
        }

        private void SaveSettings()
        {
            try
            {
                var dir = Path.GetDirectoryName(SettingsPath);
                if (!Directory.Exists(dir)) Directory.CreateDirectory(dir);
                File.WriteAllText(SettingsPath, JsonSerializer.Serialize(settings));
            }
            catch { /* 设置保存失败不影响主功能 */ }
        }

        private void BtnCapture_Click(object sender, EventArgs e)
        {
            Hide();
            tray.ShowBalloonTip(3500, "GameAutoSuspend", "3 秒后捕获当前窗口，请立即切到游戏窗口。", ToolTipIcon.Info);
            captureCountdown = 3;
            captureTimer.Start();
        }

        private void CaptureTimer_Tick(object sender, EventArgs e)
        {
            captureCountdown--;
            if (captureCountdown > 0) return;
            captureTimer.Stop();
            Show();
            WindowState = FormWindowState.Normal;

            IntPtr hwnd = Native.GetForegroundWindow();
            if (hwnd == IntPtr.Zero || hwnd == Handle)
            {
                Note("捕获失败：3 秒后前台窗口无效，或未成功切到游戏窗口。请重试。");
                return;
            }
            Native.GetWindowThreadProcessId(hwnd, out int pid);
            if (pid <= 0)
            {
                Note("捕获失败：无法取得窗口所属进程。");
                return;
            }
            if (IsForbiddenPid(pid))
            {
                Note("捕获失败：该进程在保护名单中（系统进程 / 本工具 / 常见 overlay），拒绝绑定。");
                return;
            }
            BindTo(pid, hwnd);
        }

        private void BtnBind_Click(object sender, EventArgs e)
        {
            string name = txtManualName.Text.Trim();
            if (name.Length == 0) { Note("请先填写进程名，例如 game.exe。"); return; }
            if (!name.EndsWith(".exe", StringComparison.OrdinalIgnoreCase)) name += ".exe";
            string baseName = Path.GetFileNameWithoutExtension(name);
            Process[] found;
            try { found = Process.GetProcessesByName(baseName); }
            catch (Exception ex) { Note("枚举进程失败：" + ex.Message); return; }
            if (found.Length == 0) { Note("未找到进程：" + name); return; }
            var p = found[0];
            IntPtr hwnd;
            try { hwnd = p.MainWindowHandle; } catch { hwnd = IntPtr.Zero; }
            if (hwnd == IntPtr.Zero)
            {
                Note("绑定失败：该进程没有主窗口，无法按“窗口失焦”监控。请用“捕获当前窗口”方式。");
                return;
            }
            if (IsForbiddenPid(p.Id)) { Note("该进程在保护名单中，拒绝绑定。"); return; }
            BindTo(p.Id, hwnd);
        }

        private void BindTo(int pid, IntPtr hwnd)
        {
            targetPid = pid;
            targetHwnd = hwnd;
            captured = true;
            frozen = false;
            frozenPids.Clear();
            awaySince = DateTime.MinValue;

            string procName = pid.ToString();
            try { procName = Process.GetProcessById(pid).ProcessName + ".exe"; } catch { }
            txtProc.Text = procName;
            txtPid.Text = pid.ToString();
            txtTitle.Text = GetWindowTitle(hwnd);
            RefreshTreeUi();
            SetState("已捕获", Color.FromArgb(23, 128, 72));
            Note("已捕获 PID " + pid + "，开始监控窗口焦点。");
        }

        private string GetWindowTitle(IntPtr hwnd)
        {
            var sb = new StringBuilder(512);
            int n = Native.GetWindowText(hwnd, sb, sb.Capacity);
            return n > 0 ? sb.ToString() : "(无标题窗口)";
        }

        private void BtnPause_Click(object sender, EventArgs e) => ToggleMonitoring();

        private void ToggleMonitoring()
        {
            monitoring = !monitoring;
            btnPause.Text = monitoring ? "暂停监控" : "继续监控";
            trayMonitorItem.Text = monitoring ? "暂停监控" : "继续监控";
            Note(monitoring ? "监控已继续。" : "监控已暂停；已冻结的进程保持冻结，请手动恢复。");
        }

        private void BtnResumeNow_Click(object sender, EventArgs e) => Resume(true);

        private void PollTimer_Tick(object sender, EventArgs e)
        {
            if (!captured || !monitoring || freezing || resuming || exiting) return;

            IntPtr fg = Native.GetForegroundWindow();
            if (fg == IntPtr.Zero) return;
            Native.GetWindowThreadProcessId(fg, out int fgPid);
            if (fgPid <= 0) return;

            // 工具自身窗口不视为“离开游戏”，避免调设置时把游戏冻住。
            if (fgPid == selfPid) { awaySince = DateTime.MinValue; return; }

            bool isGame = IsInTree(fgPid);
            if (isGame)
            {
                awaySince = DateTime.MinValue;
                if (frozen) Resume(true);
            }
            else
            {
                if (frozen) return;
                if (awaySince == DateTime.MinValue) awaySince = DateTime.Now;
                if ((DateTime.Now - awaySince).TotalMilliseconds >= settings.DebounceMs) Freeze();
            }
        }

        private bool IsInTree(int pid)
        {
            if (DateTime.Now - treeUpdated > TimeSpan.FromMilliseconds(800))
            {
                try { cachedTree = BuildTree(targetPid); } catch { }
                treeUpdated = DateTime.Now;
            }
            return cachedTree.Any(p => p.Pid == pid);
        }

        private async void Freeze()
        {
            if (!await opGate.WaitAsync(0)) return;
            try
            {
                if (!captured || frozen || freezing || resuming || exiting) return;
                freezing = true;
                SetState("冻结中…", Color.DarkOrange);

                // 顺序 1：先最小化窗口，等待，再冻结进程。
                if (Native.IsWindow(targetHwnd)) Native.ShowWindow(targetHwnd, Native.SW_MINIMIZE);
                await Task.Delay(settings.HideDelayMs);

                var tree = BuildTree(targetPid).Where(p => !IsForbiddenName(p.Name)).ToList();
                if (tree.Count == 0)
                {
                    Note("冻结失败：目标进程已退出，请重新捕获。");
                    SetState("运行中", Color.FromArgb(23, 128, 72));
                    return;
                }

                var ok = new List<int>();
                foreach (var proc in tree)
                {
                    IntPtr h = Native.OpenProcess(Native.PROCESS_SUSPEND_RESUME, false, proc.Pid);
                    if (h == IntPtr.Zero)
                    {
                        int err = Marshal.GetLastWin32Error();
                        Note("挂起 " + proc.Name + "(PID " + proc.Pid + ") 失败：OpenProcess 错误 " + err + FormattableString.Invariant($" (0x{err:X8})"));
                        continue;
                    }
                    try
                    {
                        int nt = Native.NtSuspendProcess(h);
                        if (nt != 0)
                            Note("挂起 " + proc.Name + "(PID " + proc.Pid + ") 失败：NTSTATUS " + FormattableString.Invariant($"0x{nt:X8}"));
                        else
                            ok.Add(proc.Pid);
                    }
                    finally { Native.CloseHandle(h); }
                }

                if (ok.Count == 0)
                {
                    Note("冻结失败：没有任何进程被成功挂起（权限不足或进程受保护）。");
                    SetState("运行中", Color.FromArgb(23, 128, 72));
                    return;
                }

                frozenPids = ok;
                frozen = true;
                awaySince = DateTime.MinValue;
                SetState("已冻结", Color.FromArgb(200, 45, 45));
                tray.ShowBalloonTip(2500, "GameAutoSuspend", "游戏已冻结：" + ok.Count + " 个进程。", ToolTipIcon.Info);
            }
            catch (Exception ex)
            {
                Note("冻结异常：" + ex.Message);
            }
            finally
            {
                freezing = false;
                opGate.Release();
            }
        }

        private async void Resume(bool restoreWindow)
        {
            if (!await opGate.WaitAsync(0)) return;
            try
            {
                if (!frozen && frozenPids.Count == 0)
                {
                    if (captured) SetState("运行中", Color.FromArgb(23, 128, 72));
                    return;
                }
                resuming = true;
                SetState("恢复中…", Color.DarkOrange);

                // 顺序 2：先解冻，等待，再还原窗口。恢复只使用冻结时记录的 PID。
                foreach (int pid in frozenPids.ToArray())
                {
                    IntPtr h = Native.OpenProcess(Native.PROCESS_SUSPEND_RESUME, false, pid);
                    if (h == IntPtr.Zero)
                    {
                        int err = Marshal.GetLastWin32Error();
                        Note("恢复 PID " + pid + " 失败：OpenProcess 错误 " + err + FormattableString.Invariant($" (0x{err:X8})"));
                        continue;
                    }
                    try
                    {
                        int nt = Native.NtResumeProcess(h);
                        if (nt != 0)
                            Note("恢复 PID " + pid + " 失败：NTSTATUS " + FormattableString.Invariant($"0x{nt:X8}"));
                    }
                    finally { Native.CloseHandle(h); }
                }

                await Task.Delay(settings.ResumeDelayMs);
                if (restoreWindow && Native.IsWindow(targetHwnd))
                {
                    Native.ShowWindow(targetHwnd, Native.SW_RESTORE);
                    Native.SetForegroundWindow(targetHwnd);
                }

                frozenPids.Clear();
                frozen = false;
                awaySince = DateTime.MinValue;
                SetState("已恢复", Color.FromArgb(20, 110, 190));
                Note("已恢复 " + (restoreWindow ? "并还原窗口。" : "（未还原窗口）。"));
            }
            catch (Exception ex)
            {
                Note("恢复异常：" + ex.Message);
            }
            finally
            {
                resuming = false;
                opGate.Release();
            }
        }

        private void ResumeAllImmediate()
        {
            if (frozenPids.Count == 0) return;
            foreach (int pid in frozenPids.ToArray())
            {
                try
                {
                    IntPtr h = Native.OpenProcess(Native.PROCESS_SUSPEND_RESUME, false, pid);
                    if (h == IntPtr.Zero) continue;
                    try { Native.NtResumeProcess(h); } finally { Native.CloseHandle(h); }
                }
                catch { }
            }
            frozenPids.Clear();
            frozen = false;
        }

        private void SystemEvents_SessionEnding(object sender, SessionEndingEventArgs e) => ResumeAllImmediate();

        private void CurrentDomain_ProcessExit(object sender, EventArgs e) => ResumeAllImmediate();

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            exiting = true;
            ResumeAllImmediate();
            base.OnFormClosing(e);
        }

        protected override void OnFormClosed(FormClosedEventArgs e)
        {
            pollTimer?.Stop();
            captureTimer?.Stop();
            try { Native.UnregisterHotKey(Handle, Native.HOTKEY_ID); } catch { }
            SystemEvents.SessionEnding -= SystemEvents_SessionEnding;
            AppDomain.CurrentDomain.ProcessExit -= CurrentDomain_ProcessExit;
            if (tray != null) { tray.Visible = false; tray.Dispose(); }
            trayMenu?.Dispose();
            base.OnFormClosed(e);
        }

        protected override void OnLoad(EventArgs e)
        {
            base.OnLoad(e);
            if (!Native.RegisterHotKey(Handle, Native.HOTKEY_ID, Native.MOD_CONTROL | Native.MOD_ALT, Native.VK_U))
                Note("全局热键 Ctrl+Alt+U 注册失败（可能被占用），仍可用窗口按钮或托盘菜单紧急解冻。");
        }

        protected override void WndProc(ref Message m)
        {
            if (m.Msg == Native.WM_HOTKEY && m.WParam.ToInt32() == Native.HOTKEY_ID)
            {
                Note("紧急热键 Ctrl+Alt+U 触发。");
                Resume(true);
            }
            base.WndProc(ref m);
        }

        private List<ProcInfo> Snapshot()
        {
            var list = new List<ProcInfo>();
            IntPtr snap = Native.CreateToolhelp32Snapshot(Native.TH32CS_SNAPPROCESS, 0);
            if (snap == IntPtr.Zero || snap == new IntPtr(-1))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "CreateToolhelp32Snapshot 失败");
            try
            {
                var pe = new Native.PROCESSENTRY32();
                pe.dwSize = (uint)Marshal.SizeOf(typeof(Native.PROCESSENTRY32));
                if (Native.Process32First(snap, ref pe))
                {
                    do
                    {
                        list.Add(new ProcInfo
                        {
                            Pid = (int)pe.th32ProcessID,
                            Parent = (int)pe.th32ParentProcessID,
                            Name = pe.szExeFile ?? string.Empty
                        });
                    }
                    while (Native.Process32Next(snap, ref pe));
                }
            }
            finally { Native.CloseHandle(snap); }
            return list;
        }

        private List<ProcInfo> BuildTree(int target)
        {
            var all = Snapshot();
            var byPid = new Dictionary<int, ProcInfo>();
            foreach (var p in all) byPid[p.Pid] = p;
            var chosen = new Dictionary<int, ProcInfo>();
            if (!byPid.ContainsKey(target)) return chosen.Values.ToList();

            // 目标进程 + 全部子孙
            var queue = new Queue<int>();
            queue.Enqueue(target);
            var visited = new HashSet<int>();
            while (queue.Count > 0)
            {
                int cur = queue.Dequeue();
                if (!visited.Add(cur)) continue;
                if (byPid.TryGetValue(cur, out var info)) chosen[cur] = info;
                foreach (var child in all.Where(x => x.Parent == cur).Select(x => x.Pid)) queue.Enqueue(child);
            }

            // 祖先（启动器）以及同父兄弟进程（崩溃处理进程等）
            int walk = target;
            var seenParent = new HashSet<int>();
            while (byPid.TryGetValue(walk, out var info) && info.Parent != 0 && info.Parent != walk && seenParent.Add(info.Parent))
            {
                int par = info.Parent;
                if (byPid.TryGetValue(par, out var parentInfo) && !IsForbiddenName(parentInfo.Name))
                {
                    chosen[par] = parentInfo;
                    if (settings.IncludeLauncher)
                    {
                        foreach (var sib in all.Where(x => x.Parent == par && !IsForbiddenName(x.Name)))
                            chosen[sib.Pid] = sib;
                    }
                }
                walk = par;
            }

            return chosen.Values.Where(p => !IsForbiddenName(p.Name)).ToList();
        }

        private bool IsForbiddenPid(int pid)
        {
            if (pid <= 0 || pid == selfPid) return true;
            try
            {
                using var p = Process.GetProcessById(pid);
                return IsForbiddenName(p.ProcessName + ".exe");
            }
            catch { return false; }
        }

        private bool IsForbiddenName(string name)
        {
            if (string.IsNullOrWhiteSpace(name)) return true;
            if (ForbiddenNames.Contains(name)) return true;
            if (name.Equals(selfName, StringComparison.OrdinalIgnoreCase)) return true;
            return false;
        }

        private void RefreshTreeUi()
        {
            lstTree.Items.Clear();
            List<ProcInfo> tree;
            try { tree = BuildTree(targetPid); } catch (Exception ex) { Note("读取进程树失败：" + ex.Message); return; }
            foreach (var p in tree.OrderBy(p => p.Pid))
                lstTree.Items.Add(p.Pid + "  " + p.Name + (p.Pid == targetPid ? "  ← 主进程" : ""));
            lblTree.Text = "进程树：共 " + tree.Count + " 个（白名单已排除）";
        }

        private void SetState(string text, Color color)
        {
            if (lblState.InvokeRequired) { lblState.BeginInvoke(new Action(() => SetState(text, color))); return; }
            lblState.Text = text;
            lblState.ForeColor = color;
        }

        private void Note(string message)
        {
            if (lblMessage.InvokeRequired) { lblMessage.BeginInvoke(new Action(() => Note(message))); return; }
            lblMessage.Text = "[" + DateTime.Now.ToString("HH:mm:ss") + "] " + message;
        }
    }
}

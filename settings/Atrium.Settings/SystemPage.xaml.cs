using Microsoft.UI.Xaml;
using Microsoft.UI.Xaml.Controls;

namespace Atrium.Settings;

/// <summary>Language, Windows startup, and shell integration controls.</summary>
public sealed partial class SystemPage : UserControl
{
    private Func<BarSettings>? _settings;
    private Func<bool>? _isLoading;
    private Action? _onChanged;
    private bool _populating;

    public SystemPage()
    {
        InitializeComponent();
    }

    internal event RoutedEventHandler? AdminActionClicked;

    internal void UpdateAdminCard(AdminCardState model)
    {
        AdminStatusText.Text = model.Status;
        AdminNoteText.Text = model.Note;
        AdminActionButton.Visibility = model.ButtonVisible ? Visibility.Visible : Visibility.Collapsed;
        AdminActionButton.Content = model.ButtonText ?? string.Empty;
        AdminActionButton.IsEnabled = model.ButtonEnabled;
    }

    internal void Bind(Func<BarSettings> settings, Func<bool> isLoading, Action onChanged)
    {
        _settings = settings;
        _isLoading = isLoading;
        _onChanged = onChanged;
        PopulateLanguagePicker();
        StartupSwitch.IsEnabled = !CoreClient.Development;
        StartupMethodPicker.IsEnabled = !CoreClient.Development;
        if (CoreClient.Development)
        {
            string tip = Loc.T("Development builds do not change Windows startup.");
            ToolTipService.SetToolTip(StartupSwitch, tip);
            ToolTipService.SetToolTip(StartupMethodPicker, tip);
        }
    }

    internal void Load(BarSettings s)
    {
        HideTaskbarSwitch.IsOn = s.HideTaskbar;
        KeepTaskbarWindowSwitch.IsOn = s.HideTaskbarKeepWindow;
        PeekSwitch.IsOn = s.WindowPeek;
        HideBannersSwitch.IsOn = s.HideBanners;
        WinKeySwitch.IsOn = s.WinKeyStart;
        WinNumbersSwitch.IsOn = s.WinNumbers;
        RemoteVisibleSwitch.IsOn = s.RemoteVisible;
        UpdateGlass(s);
        PauseDuringGamesSwitch.IsOn = s.PauseDuringGames;
        StartupSwitch.IsOn = s.StartOnLogin;
        UpdateStartupMethodState(s);

        string currentLanguage = s.Language == "zh" ? "zh-Hans" : s.Language;
        LanguagePicker.SelectedIndex = 0;
        for (int i = 0; i < LanguagePicker.Items.Count; i++)
        {
            if (LanguagePicker.Items[i] is ComboBoxItem item && (item.Tag as string) == currentLanguage)
                LanguagePicker.SelectedIndex = i;
        }
    }

    private void UpdateStartupMethodState(BarSettings s)
    {
        string mode = s.StartupMode == "task" ? "task" : "run";
        StartupMethodPicker.SelectedIndex = mode == "task" ? 1 : 0;
        StartupMethodPicker.IsEnabled = !CoreClient.Development && s.StartOnLogin;
    }

    // The picker follows locales/manifest.json: adding a language file and a
    // manifest entry is enough; no code change here.
    private void PopulateLanguagePicker()
    {
        _populating = true;
        LanguagePicker.Items.Clear();
        LanguagePicker.Items.Add(new ComboBoxItem { Content = Loc.T("Follow system"), Tag = "auto" });
        foreach (var (tag, name) in Loc.Languages)
            LanguagePicker.Items.Add(new ComboBoxItem { Content = name, Tag = tag });
        _populating = false;
    }

    private void Apply(Action<BarSettings> update)
    {
        if (_populating || _isLoading?.Invoke() != false || _settings == null) return;
        update(_settings());
        _onChanged?.Invoke();
    }

    private void OnLanguageChanged(object sender, SelectionChangedEventArgs e) =>
        Apply(s => s.Language = (LanguagePicker.SelectedItem as ComboBoxItem)?.Tag as string ?? "auto");

    private void OnStartupToggled(object sender, RoutedEventArgs e)
    {
        Apply(s =>
        {
            s.StartOnLogin = StartupSwitch.IsOn;
            StartupMethodPicker.IsEnabled = !CoreClient.Development && s.StartOnLogin;
        });
    }

    private void OnStartupMethodChanged(object sender, SelectionChangedEventArgs e)
    {
        if (_populating || _isLoading?.Invoke() != false || _settings == null) return;
        if (StartupMethodPicker.SelectedItem is not ComboBoxItem { Tag: string raw }) return;
        string mode = raw == "task" ? "task" : "run";
        if (string.Equals(_settings().StartupMode, mode, StringComparison.Ordinal)) return;
        Apply(s => s.StartupMode = mode);
    }

    private void OnHideTaskbarToggled(object sender, RoutedEventArgs e) => Apply(s => s.HideTaskbar = HideTaskbarSwitch.IsOn);
    private void OnKeepTaskbarWindowToggled(object sender, RoutedEventArgs e) => Apply(s => s.HideTaskbarKeepWindow = KeepTaskbarWindowSwitch.IsOn);
    private void OnPeekToggled(object sender, RoutedEventArgs e) => Apply(s => s.WindowPeek = PeekSwitch.IsOn);
    private void OnHideBannersToggled(object sender, RoutedEventArgs e) => Apply(s => s.HideBanners = HideBannersSwitch.IsOn);
    private void OnWinKeyToggled(object sender, RoutedEventArgs e) => Apply(s => s.WinKeyStart = WinKeySwitch.IsOn);
    private void OnWinNumbersToggled(object sender, RoutedEventArgs e) => Apply(s => s.WinNumbers = WinNumbersSwitch.IsOn);
    private bool _syncingGlass;
    private (int Available, int Total)? _support;
    internal bool ShowsGlass => LiveGlass.Visibility == Visibility.Visible;
    internal event Action? GlassRequested;

    internal void SetGlassSupport((int Available, int Total)? support)
    {
        _support = support;
        if (_settings != null) UpdateGlass(_settings());
    }

    private void UpdateGlass(BarSettings s)
    {
        var visibility = s.RemoteVisible ? Visibility.Visible : Visibility.Collapsed;
        if (LiveGlass.Visibility != visibility)
        {
            LiveGlass.Visibility = visibility;
            // ResponsiveGrid skips collapsed children during measure. Reflow the row when the tile enters or leaves it.
            (LiveGlass.Parent as ResponsiveGrid)?.InvalidateMeasure();
        }
        bool enabled = _support is { Available: > 0 };
        _syncingGlass = true;
        try
        {
            LiveGlass.IsEnabled = enabled;
            LiveGlass.IsOn = enabled && s.RemoteGlass;
            LiveGlass.Opacity = enabled ? 1 : 0.5;
            LiveGlass.Note = _support switch
            {
                null => Loc.T("Glass availability is checked when Atrium is running."),
                { Available: 0 } => Loc.T("Live glass is unavailable on the connected displays. The taskbar stays transparent."),
                var (available, total) when available < total => Loc.T("Only supported displays use live glass. Other displays stay transparent."),
                _ => Loc.T("Keep real-time blur and refraction during remote access. May increase GPU usage.")
            };
            Microsoft.UI.Xaml.Automation.AutomationProperties.SetHelpText(LiveGlass.Switch, LiveGlass.Note);
        }
        finally { _syncingGlass = false; }
    }

    private void OnRemoteVisibleToggled(object sender, RoutedEventArgs e)
    {
        Apply(s =>
        {
            s.RemoteVisible = RemoteVisibleSwitch.IsOn;
            UpdateGlass(s);
        });
        GlassRequested?.Invoke();
    }

    private void OnRemoteGlassToggled(object sender, RoutedEventArgs e)
    {
        if (!_syncingGlass && LiveGlass.IsEnabled) Apply(s => s.RemoteGlass = LiveGlass.IsOn);
    }
    private void OnPauseDuringGamesToggled(object sender, RoutedEventArgs e) => Apply(s => s.PauseDuringGames = PauseDuringGamesSwitch.IsOn);
    private void OnAdminActionClicked(object sender, RoutedEventArgs e) => AdminActionClicked?.Invoke(sender, e);
}

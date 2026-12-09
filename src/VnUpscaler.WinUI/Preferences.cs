// SPDX-License-Identifier: GPL-3.0-only
using System.Globalization;
using System.Reflection;
using System.Text.Json;

namespace VnUpscaler.WinUI;

internal sealed record Preferences(string Language = "system", string Theme = "system")
{
    private static readonly string FileName = Path.Combine(HostSession.DataRoot, "config", "ui-preferences.json");

    public static Preferences Load()
    {
        try
        {
            if (!File.Exists(FileName)) return new Preferences();
            var saved = JsonSerializer.Deserialize<Preferences>(File.ReadAllText(FileName));
            return new Preferences(saved is not null && Strings.Languages.Any(option => option.Code == saved.Language)
                    ? saved.Language : "system",
                saved?.Theme is "light" or "dark" ? saved.Theme : "system");
        }
        catch (IOException) { return new Preferences(); }
        catch (UnauthorizedAccessException) { return new Preferences(); }
        catch (JsonException) { return new Preferences(); }
    }

    public bool Save()
    {
        var temporary = FileName + "." + Guid.NewGuid().ToString("N") + ".tmp";
        var ownsTemporary = false;
        try
        {
            var directory = Directory.CreateDirectory(Path.GetDirectoryName(FileName)!);
            if ((directory.Attributes & FileAttributes.ReparsePoint) != 0) return false;
            using (var staged = new FileStream(temporary, FileMode.CreateNew, FileAccess.Write, FileShare.None))
            {
                ownsTemporary = true;
                JsonSerializer.Serialize(staged, this);
                staged.Flush(flushToDisk: true);
            }
            File.Move(temporary, FileName, overwrite: true);
            ownsTemporary = false;
            return true;
        }
        catch (IOException) { return false; }
        catch (UnauthorizedAccessException) { return false; }
        finally
        {
            try { if (ownsTemporary) File.Delete(temporary); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }
}

internal sealed class Strings
{
    internal static readonly (string Code, string? Name)[] Languages =
        [("system", null), ("zh-Hans", "简体中文"), ("zh-Hant", "繁體中文"), ("ja", "日本語"), ("en", "English")];

    private readonly Dictionary<string, string> _entries;

    public Strings(string preference)
    {
        Language = preference == "system" ? SystemLanguage(CultureInfo.CurrentUICulture) : preference;
        using var source = Assembly.GetExecutingAssembly().GetManifestResourceStream($"VnUpscaler.WinUI.Strings.{Language}.json");
        _entries = source is null ? throw new InvalidOperationException($"Missing interface language: {Language}")
            : JsonSerializer.Deserialize<Dictionary<string, string>>(source)!;
    }

    public string Language { get; }
    public string this[string key] => _entries[key];

    private static string SystemLanguage(CultureInfo culture)
    {
        for (var locale = culture; !string.IsNullOrEmpty(locale.Name); locale = locale.Parent)
        {
            if (locale.Name is "zh-Hant" or "zh-Hans") return locale.Name;
        }
        return culture.TwoLetterISOLanguageName switch { "ja" => "ja", "zh" => "zh-Hans", _ => "en" };
    }
}

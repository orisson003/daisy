// Windows.Foundation.Metadata.ApiInformation: how a desktop program asks whether a Windows 10 API exists before it
// uses one (Greenshot's toast notifications). The Mac has none of the Windows Runtime, so every answer is no, and the
// program takes the path it takes on a Windows version without that API (Greenshot falls back to its own balloon).
namespace Windows.Foundation.Metadata
{
    public static class ApiInformation
    {
        public static bool IsTypePresent(string typeName) => false;
        public static bool IsMethodPresent(string typeName, string methodName) => false;
        public static bool IsMethodPresent(string typeName, string methodName, uint inputParameterCount) => false;
        public static bool IsEventPresent(string typeName, string eventName) => false;
        public static bool IsPropertyPresent(string typeName, string propertyName) => false;
        public static bool IsReadOnlyPropertyPresent(string typeName, string propertyName) => false;
        public static bool IsWriteablePropertyPresent(string typeName, string propertyName) => false;
        public static bool IsEnumNamedValuePresent(string enumTypeName, string valueName) => false;
        public static bool IsApiContractPresent(string contractName, ushort majorVersion) => false;
        public static bool IsApiContractPresent(string contractName, ushort majorVersion, ushort minorVersion) => false;
    }
}

// Windows.Media.Ocr: Windows 10's text recognition. No recogniser languages here, so a program skips OCR the way it
// does on a Windows with no OCR language installed (Greenshot then offers no OCR destination).
namespace Windows.Globalization
{
    public sealed class Language
    {
        public Language(string languageTag) { LanguageTag = languageTag; }
        public string LanguageTag { get; }
        public string DisplayName => LanguageTag;
        public string NativeName => LanguageTag;
    }
}
namespace Windows.Media.Ocr
{
    public sealed class OcrEngine
    {
        public static System.Collections.Generic.IReadOnlyList<Windows.Globalization.Language> AvailableRecognizerLanguages { get; } = new Windows.Globalization.Language[0];
        public static bool IsLanguageSupported(Windows.Globalization.Language language) => false;
        public static OcrEngine TryCreateFromLanguage(Windows.Globalization.Language language) => null;
        public static OcrEngine TryCreateFromUserProfileLanguages() => null;
        public static uint MaxImageDimension => 0;
    }
}

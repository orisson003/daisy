using System; using System.Collections.Generic; using System.Drawing; using System.ComponentModel;
namespace SetLib {
  public class IniPropertyAttribute : Attribute { }
  public enum Mode { A, B }
  [TypeConverter(typeof(PtConverter))] public struct Pt { public int X; }
  public class PtConverter : TypeConverter { }
  public class Cfg {
    [IniProperty] public List<string> Names { get; set; }
    [IniProperty] public Dictionary<string, string> Map { get; set; }
    [IniProperty] public Color Colour { get; set; }
    [IniProperty] public Pt Where { get; set; }
    [IniProperty] public List<Mode> Modes { get; set; }
    [Obsolete] public List<int> NotASetting { get; set; }
  } }

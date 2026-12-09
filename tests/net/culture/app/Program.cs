foreach (var t in new[] { "en-US", "de-DE", "de-x-franconia", "sr-Cyrl-RS", "kab-DZ", "zz-QQ", "not a tag" })
    System.Console.WriteLine(t + " -> " + GsLike.Language.ScanFiles(t));

namespace Hello
{
    public partial class MainWindow : System.Windows.Window
    {
        public MainWindow() { InitializeComponent(); }
        int n;
        void OnClick(object s, System.Windows.RoutedEventArgs e) => Title = $"Clicked {++n}";
    }
}

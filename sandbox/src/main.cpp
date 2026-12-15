#include <iostream>
#include <vector>

using namespace std;

enum Finding
{
    EVEN,
    ODD
};

int main()
{
    int n;
    cin >> n;

    int e = 0;
    int o = 0;
    int p = 0;
    Finding f = EVEN;

    vector<int> inputs(n);

    for (int i = 0; i < n; i++)
        cin >> inputs[i];

    for (int i = 0; i < 3; i++)
    {
        if (inputs[i] % 2 == 0)
            e++;
        else o++;
    }

    e > o ? f = ODD : f = EVEN;

    for (int i = 0; i < n; i++)
    {
        if (f == EVEN)
        {
            if (inputs[i] % 2 == 0)
            {
                p = i + 1;
                break;
            }
        }
        else
        {
            if (inputs[i] % 2 != 0)
            {
                p = i + 1;
                break;
            }
        }
    }

    cout << p;
}

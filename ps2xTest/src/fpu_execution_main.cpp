#include "MiniTest.h"
#include <cstdlib>
#include <iostream>

void register_generated_fpu_execution_tests();

int main()
{
    register_generated_fpu_execution_tests();
    const int result = MiniTest::Run();
    std::cout.flush();
    std::cerr.flush();
    std::_Exit(result);
}

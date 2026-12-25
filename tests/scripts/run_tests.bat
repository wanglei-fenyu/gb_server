@echo off
rem 一键运行 tests/ 下的测试；参数透传给 run_tests.py
rem 用法:
rem   tests\scripts\run_tests.bat unit
rem   tests\scripts\run_tests.bat all
python "%~dp0run_tests.py" %*

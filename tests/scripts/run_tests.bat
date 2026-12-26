@echo off
rem Run tests under tests/ with one command; arguments are passed through to run_tests.py
rem Usage:
rem   tests\scripts\run_tests.bat unit
rem   tests\scripts\run_tests.bat all
python "%~dp0run_tests.py" %*
